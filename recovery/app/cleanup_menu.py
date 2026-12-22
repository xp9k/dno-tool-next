"""Очистка журналов и копий Recovery в консоли."""

from __future__ import annotations

import re
from typing import Any

import agent
from console import Console
from core.hosts.partitions.model import size_text
from storage import storage

SECTION = "Очистка"
LOG_NAME = re.compile(r"(\d{4})(\d\d)(\d\d)-(\d\d)(\d\d)\d\d-(\w+)\.log")
BOOTS = {"manual": "вручную", "operator": "оператором", "job": "для задания"}


def log_title(name: str) -> str:
    match = LOG_NAME.fullmatch(name)
    if not match:
        return name
    year, month, day, hour, minute, boot = match.groups()
    return f"{day}.{month}.{year} {hour}:{minute}   загружен {BOOTS.get(boot, boot)}"


def cleanup_groups(kept: dict[str, Any]) -> list[tuple[str, list[dict[str, Any]]]]:
    """Группы дерева отметок. У строки, кроме текста, размер (size) и что удалять: log, previous или grub."""
    groups = [("Журналы сеансов Recovery", [
        {"text": f"{log_title(item['name'])}   {size_text(item['size'])}", "size": item["size"], "log": item["name"],
         "enabled": not item["current"], "reason": "журнал этого сеанса ещё пишется"} for item in kept["logs"]])]
    if kept["previous"]:
        size = kept["previous"]["size"]
        groups.append(("Предыдущая версия Recovery", [
            {"text": f"Образ и настройки для отката   {size_text(size)}", "size": size,
             "previous": kept["previous"]["id"], "enabled": True, "reason": ""}]))
    names = dict.fromkeys((item["system"], item["name"]) for item in kept["grub"])
    for system, name in names:
        groups.append((f"Копии настроек GRUB: {name}", [
            {"text": f"{item['time']}   {item['title']}   {size_text(item['size'])}", "size": item["size"],
             "grub": {"system": system, "id": item["id"]}, "enabled": True, "reason": ""}
            for item in kept["grub"] if item["system"] == system]))
    return [group for group in groups if group[1]]


class CleanupMenu(Console):
    def cleanup(self) -> None:
        """Отметки, подтверждение и удаление. Сама установленная система и разделы не меняются."""
        kept = self.cleanup_run("Чтение журналов и копий...", {"action": "kept"})
        reasons = [text for text in (kept["esp_reason"], kept["grub_reason"]) if text]
        groups = cleanup_groups(kept)
        if not any(item["enabled"] for _, items in groups for item in items):
            self.dialog("Удалять нечего", ["Журналов прошлых сеансов, копий настроек GRUB и предыдущей версии Recovery "
                                           "нет.", *reasons], section=SECTION)
            return

        def total(marked: set[tuple[int, int]]) -> str:
            size = sum(groups[g][1][i]["size"] for g, i in marked)
            return f"Отмечено: {len(marked)}, {size_text(size)}"

        marked: set[tuple[int, int]] | None = None
        while True:
            marked = self.tree_checklist("Что удалить", groups, section=SECTION, total=total, marked=marked,
                                         empty="Отметьте, что удалить (Пробел)")
            if marked is None:
                return
            chosen = [(groups[g][0], groups[g][1][i]) for g, i in sorted(marked)]
            lines = [f"{head}: {item['text']}" for head, item in chosen]
            if any("previous" in item for _, item in chosen):
                lines.insert(0, "Внимание: вернуть предыдущую версию Recovery будет нельзя.")
            if any("grub" in item for _, item in chosen):
                lines.insert(0, "Внимание: удалённые настройки GRUB вернуть будет нельзя.")
            if self.dialog(f"Удалить отмеченное? {total(marked)}", lines, ("Отмена", "Удалить"), section=SECTION) == 1:
                break
        reply = self.cleanup_run("Удаление...", {
            "action": "clean", "logs": [item["log"] for _, item in chosen if "log" in item],
            "previous": next((item["previous"] for _, item in chosen if "previous" in item), ""),
            "grub": [item["grub"] for _, item in chosen if "grub" in item]})
        if reply["errors"]:
            self.dialog("Ошибка: удалено не всё", reply["errors"], section=SECTION)
        else:
            self.dialog("Отмеченное удалено", lines, section=SECTION)

    def cleanup_run(self, text: str, params: dict[str, Any]) -> dict[str, Any]:
        """Замок дисков держится только на время работы с ними: пока открыт список, сервер не ждёт."""
        self.header(SECTION)
        self.line(2, text)
        self.screen.refresh()
        if not agent.lock.acquire(timeout=10):
            raise ValueError("Диск занят: дождитесь окончания операции")
        try:
            if agent.departing():
                raise ValueError(agent.departure())
            return storage(self.profile, params)
        finally:
            agent.lock.release()
