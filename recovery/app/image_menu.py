"""Выбор и восстановление образов в консоли."""

from __future__ import annotations

import re
import time
from typing import Any

import agent
from console import Back, Console
from core.hosts.partitions import model


# Назначение раздела образа, когда точки подключения нет.
ROLE_TEXT = {"system": "системный раздел", "efi": "раздел EFI", "boot": "раздел загрузки", "swap": "подкачка"}


def created_text(value: str) -> str:
    """2026-12-09T15:03:00+0300 -> 09.12.2026 15:03."""
    if not re.match(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}", value or ""):
        return value or "дата неизвестна"
    return f"{value[8:10]}.{value[5:7]}.{value[:4]} {value[11:16]}"


def plural(count: int, one: str, few: str, many: str) -> str:
    """1 раздел, 2 раздела, 5 разделов."""
    tail = count % 100
    word = one if tail % 10 == 1 and tail != 11 else few if 2 <= tail % 10 <= 4 and not 12 <= tail <= 14 else many
    return f"{count} {word}"


def duration_text(seconds: float) -> str:
    seconds = int(seconds)
    if seconds < 60:
        return f"{seconds} с"
    if seconds < 3600:
        return f"{seconds // 60} мин {seconds % 60:02} с"
    return f"{seconds // 3600} ч {seconds // 60 % 60:02} мин"


def image_part_text(part: dict[str, Any]) -> str:
    """Раздел образа: назначение (точка подключения или роль), ФС, метка, размер и прежнее имя устройства."""
    bits = [part.get("mount") or ROLE_TEXT.get(part.get("role") or "") or "раздел данных",
            part.get("fstype") or "без ФС"]
    if part.get("label"):
        bits.append(f"«{part['label']}»")
    bits.append(model.size_text(part.get("size") or 0))
    used = part.get("used")
    if isinstance(used, int) and used > 0:
        bits.append(f"занято {model.size_text(used)}")
    text = ", ".join(bits)
    return text + f" (был {part['path']})" if part.get("path") else text


def image_text(item: dict[str, Any]) -> str:
    """Строка списка образов: дата, компьютер, разделы и объём, имя файла."""
    source = item.get("host") or "компьютер неизвестен"
    if item.get("own"):
        source += " (этот компьютер)"
    parts = plural(len(item.get("partitions") or []), "раздел", "раздела", "разделов")
    return f"{created_text(item.get('created') or '')}   {source}   {parts}, {model.size_text(item.get('bytes') or 0)}" \
           f"   {item.get('name') or ''}"


def restore_effect(choice: str) -> str:
    """Что произойдёт с местом назначения при выбранном варианте плана."""
    kind = choice.split(":", 1)[0]
    if kind == "free":
        return "На свободном месте диска будет создан новый раздел, остальные разделы не меняются."
    if kind == "merge":
        return "Файлы образа будут записаны в раздел поверх существующих, остальные файлы раздела останутся."
    return "Внимание: всё содержимое раздела назначения будет удалено и заменено содержимым образа."


class ImageMenu(Console):
    def core(self, title: str, text: str, kind: str, **data: Any) -> dict[str, Any]:
        """Запрос к ядру с экраном ожидания; Esc отменяет ожидание (Back)."""
        self.header(title)
        self.put(2, 2, text, self.bright)
        self.put(4, 2, "Ответ готовит dno-tool на компьютере оператора, обычно это несколько секунд.")
        self.put(self.h - 1, 0, "  Esc  Отмена".ljust(self.w), self.bar)
        self.screen.refresh()
        self.screen.timeout(0)
        pressed = []

        def cancel() -> bool:
            if self.screen.getch() == 27:
                pressed.append(True)
            return bool(pressed)

        try:
            return agent.ask_core(kind, data, cancel=cancel)
        except ValueError:
            if pressed:
                raise Back from None
            raise
        finally:
            self.screen.timeout(1000)

    def images(self) -> None:
        n = self.choose("Образы и копирование", ["Восстановить раздел из образа dno-tool (по сети)",
                                                 "Поблочная копия раздела на другой диск"])
        if n == 0:
            agent.console = True
            try:
                self.restore()
            finally:
                agent.console = False
        elif n == 1:
            if not agent.lock.acquire(blocking=False):
                raise ValueError("Диск занят")
            try:
                self.clone()
            finally:
                agent.lock.release()

    def restore(self) -> None:
        """Восстановление раздела из хранилища образов dno-tool: образ, раздел, место, подтверждение, ход."""
        section = "Восстановление из образа"
        if not agent.connected.is_set():
            answer = self.dialog("Нет связи с dno-tool", [
                "Образы хранятся на компьютере с dno-tool и передаются по сети, поэтому нужна связь с ним.",
                "Подключите dno-tool: «Подключить dno-tool» (F3) с IPv4 и портом из журнала dno-tool, "
                "или на компьютере оператора в окне «Рекавери» выберите этот хост и нажмите «Подключиться по IP».",
                "Когда связь появится (вверху экрана «dno-tool: ...»), откройте этот пункт снова."],
                ("Назад", "Подключить dno-tool (F3)"), section=section)
            if answer == 1:
                self.pair()
            return
        catalog = self.core(section, "Запрос списка образов у dno-tool...", "catalog")
        items = catalog.get("items") or []
        if not items:
            self.dialog("Образов пока нет", [
                "В хранилище образов dno-tool нет ни одного образа раздела.",
                "Образ создаётся в dno-tool: редактор разделов, кнопка «Сохранить в образ» (хост в системе).",
                f"Папка хранилища на компьютере dno-tool: {catalog.get('directory') or 'не задана'}"],
                section=section)
            return
        own = sum(1 for it in items if it.get("own"))
        title = ("Выберите образ. Сначала образы этого компьютера, новые сверху" if own else
                 "Образов этого компьютера нет. Образы других компьютеров, новые сверху")
        if catalog.get("more"):
            title += f" (показаны первые {len(items)})"
        while True:
            i = self.choose(title, [image_text(it) for it in items], section=section)
            if i < 0:
                return
            item = items[i]
            parts = item["partitions"]
            if len(parts) == 1:
                part = parts[0]
            else:
                j = self.choose(f"Какой раздел образа {item['name']} восстановить?",
                                [image_part_text(p) for p in parts], section=section)
                if j < 0:
                    continue
                part = parts[j]
            if self.restore_target(item, part):
                return

    def restore_target(self, item: dict[str, Any], part: dict[str, Any]) -> bool:
        """Место назначения, подтверждение и запуск; False - вернуться к выбору образа."""
        section = "Восстановление из образа"
        what = image_part_text(part)
        plan = self.core(section, "Проверка дисков этого компьютера и вариантов...", "plan",
                         image=item["image"], key=part["key"])
        choices = plan.get("choices") or []
        if not any(c["enabled"] for c in choices):
            reasons = [f"{c['text']}: {c['reason']}" for c in choices if c.get("reason")]
            self.dialog("Этот раздел некуда восстановить на этом компьютере",
                        [plan.get("reason") or "Подходящего раздела или свободного места нет.", *reasons,
                         "Освободите место в «Диски и разделы» или выберите другой раздел образа."], section=section)
            return False
        recommended = plan.get("choice") or ""
        labels = []
        for c in choices:
            text = c["text"]
            if not c["enabled"]:
                text += f"   (недоступно: {c['reason'] or 'нет'})"
            elif c["value"] == recommended:
                text += "   - рекомендуется"
            labels.append(text)
        start = next((n for n, c in enumerate(choices) if c["value"] == recommended and c["enabled"]),
                     next(n for n, c in enumerate(choices) if c["enabled"]))
        while True:
            k = self.choose(f"Куда восстановить {what}?", labels, section=section, start=start)
            if k < 0:
                return False
            start = k
            if choices[k]["enabled"]:
                break
            self.dialog("Этот вариант недоступен", [choices[k]["reason"] or "Выберите другой вариант"], section=section)
        choice = choices[k]
        if choice["value"] != plan.get("choice") or not plan.get("active"):
            plan = self.core(section, "Проверка выбранного варианта...", "plan",
                             image=item["image"], key=part["key"], choice=choice["value"])
            if plan.get("choice") != choice["value"] or not plan.get("active"):
                raise ValueError(plan.get("reason") or "Выбранный вариант недоступен")
        total = int(plan.get("total") or 0)
        lines = [f"Образ: {item['name']}, {created_text(item.get('created') or '')}, {item.get('host') or 'компьютер неизвестен'}",
                 f"Раздел образа: {what}",
                 f"Куда: {choice['text']}"]
        if plan.get("mount"):
            lines.append(f"Подключение в системе: {plan['mount']} (строка в /etc/fstab)")
        if total:
            lines.append(f"Передать по сети: {model.size_text(total)}")
        lines += ["", restore_effect(choice["value"])]
        lines += [f"Внимание: {w}" for w in plan.get("warnings") or []]
        lines += ["", "Не выключайте компьютер и не отключайте сеть до конца восстановления."]
        if self.dialog("Проверьте и подтвердите восстановление", lines, ("Отмена", "Восстановить"),
                       section=section) != 1:
            return False
        reply = self.core(section, "Запуск восстановления...", "restore", image=item["image"],
                          key=part["key"], choice=choice["value"], plan_hash=plan.get("plan_hash"))
        agent.record(f"Восстановление из образа {item['name']}: {what} -> {choice['text']}")
        self.restoring = dict(done=reply["id"] + ":done", total=int(reply.get("total") or total), name=item["name"],
                              what=what, target=choice["text"], started=time.monotonic())
        self.restore_progress()
        return True

    def restore_progress(self) -> None:
        """Ход восстановления до итога ядра; Esc возвращает в меню, восстановление продолжается."""
        job = self.restoring
        if job is None:
            return
        total = job["total"]
        received = 0
        sending = 0.0
        self.screen.timeout(1000)
        while True:
            with agent.answered:
                result = agent.replies.pop(job["done"], None)
            if result is not None:
                break
            if agent.transfer["active"]:
                received = agent.transfer["done"]
                sending = sending or time.monotonic()
            self.header("Восстановление из образа")
            self.put(2, 2, job["name"], self.accent)
            self.put(3, 2, f"{job['what']}  ->  {job['target']}")
            self.put(5, 2, agent.status, self.bright)
            if not agent.connected.is_set():
                self.put(6, 2, "Нет связи с dno-tool. Проверьте сеть и программу на компьютере оператора.", self.warn)
            if received:
                percent = min(100, received * 100 // total) if total else 0
                width = max(10, self.w - 12)
                filled = width * percent // 100
                self.put(8, 2, "[" + "#" * filled + "." * (width - filled) + f"] {percent:3}%", self.good)
                line = f"Принято {model.size_text(received)} из {model.size_text(total)}"
                rate = received / max(1.0, time.monotonic() - sending)
                line += f"   {model.size_text(int(rate))}/с"
                if rate and total > received:
                    line += f"   осталось около {duration_text((total - received) / rate)}"
                self.put(9, 2, line)
            else:
                self.put(8, 2, "Подготовка: dno-tool проверяет разметку и готовит раздел, затем начнётся передача.")
            self.put(11, 2, f"Прошло {duration_text(time.monotonic() - job['started'])}")
            self.put(13, 2, "Не выключайте питание. Ход виден и в окне dno-tool.", self.warn)
            self.put(self.h - 1, 0, "  Esc  В меню (восстановление продолжится, вернуться - «Образы и копирование»)"
                     .ljust(self.w), self.bar)
            self.screen.refresh()
            if self.screen.getch() == 27:
                return
        self.restoring = None
        notes = [f"Внимание: {w}" for w in result.get("warnings") or []]
        took = duration_text(time.monotonic() - job["started"])
        if result.get("ok"):
            agent.record(f"Восстановление из образа {job['name']} завершено за {took}")
            answer = self.dialog("Восстановление завершено", [
                f"Раздел восстановлен из образа {job['name']} за {took}.", f"Куда: {job['target']}", *notes,
                "", "Чтобы загрузить систему, перезагрузите компьютер."],
                ("В меню", "Перезагрузить компьютер"), section="Восстановление из образа")
            if answer == 1:
                self.reboot()
        else:
            error = result.get("error") or "Ошибка"
            agent.record(f"Восстановление из образа {job['name']}: {error}")
            self.dialog("Ошибка восстановления", [error, *notes, "",
                                                  "Подробности - в журнале (F4) и в окне dno-tool."],
                        section="Восстановление из образа")
