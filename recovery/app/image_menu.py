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


def uuid_text(row: dict[str, Any]) -> str:
    """Какой UUID получит раздел после восстановления (по строке плана)."""
    if row.get("fs_uuid"):
        return "UUID раздела образа"
    if row.get("keep_uuid") and row.get("action") == "replace":
        return "прежний UUID раздела назначения"
    return "новый UUID"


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

    def offline(self, section: str, why: str) -> None:
        """Связи с ядром нет: что делать (Recovery подключается сам, F3 - другой адрес)."""
        answer = self.dialog("Нет связи с dno-tool", [
            why,
            f"Recovery подключается к ядру сам по адресу из профиля. Сейчас: {agent.status}.",
            "Проверьте сеть (F2) и что dno-tool запущен. "
            "Другой адрес ядра можно указать в «Подключить dno-tool» (F3).",
            "Когда связь появится (вверху экрана «dno-tool: ...»), откройте этот пункт снова."],
            ("Назад", "Подключить dno-tool (F3)"), section=section)
        if answer == 1:
            self.pair()

    def install_network(self) -> None:
        """Установка системы с ISO из хранилища dno-tool: установщик загружается в память по сети."""
        section = "Установка с dno-tool"
        if not agent.connected.is_set():
            self.offline(section, "Образы ISO хранятся на компьютере с dno-tool, установщик передаётся по сети.")
            return
        agent.console = True
        try:
            self._install_network(section)
        finally:
            agent.console = False

    def _install_network(self, section: str) -> None:
        catalog = self.core(section, "Запрос списка образов ISO у dno-tool...", "iso_catalog")
        items = catalog.get("items") or []
        if not items:
            self.dialog("Образов ISO нет", [
                "В папке образов ISO dno-tool нет ни одного файла .iso.",
                f"Положите образ МОС в папку на компьютере dno-tool: {catalog.get('directory') or 'не задана'}",
                "(«Настройки ядра» > «Хранение данных» > «Папка образов ISO»)."], section=section)
            return
        try:
            memory = int(open("/proc/meminfo").read().split("MemTotal:")[1].split()[0]) * 1024
        except (OSError, ValueError, IndexError):
            memory = 0
        labels = []
        for it in items:
            text = f"{it.get('label') or it.get('name')}   {model.size_text(it.get('size') or 0)}   {it.get('iso')}"
            if it.get("error"):
                text += f"   (недоступно: {it['error']})"
            elif memory and memory < int(it.get("live_size") or 0) + 2 * 1024 ** 3:
                text += "   (мало памяти)"
            labels.append(text)
        while True:
            i = self.choose("Какую систему установить? Новые образы сверху", labels, section=section)
            if i < 0:
                return
            item = items[i]
            if item.get("error"):
                self.dialog("Этот образ недоступен", [item["error"]], section=section)
                continue
            need = int(item.get("live_size") or 0) + 2 * 1024 ** 3
            if memory and memory < need:
                self.dialog("Мало памяти", [f"Установщик загружается в память целиком: нужно около "
                                            f"{model.size_text(need)}, у этого компьютера {model.size_text(memory)}."],
                            section=section)
                continue
            lang = self.choose("Язык установщика", ["Русский", "English"], section=section)
            if lang < 0:
                continue
            if self.dialog("Установить систему?", [
                    f"Образ: {item.get('label') or item.get('name')} ({item.get('iso')})",
                    "Recovery загрузит установщик в память по сети и передаст ему управление (kexec).",
                    "Диски не меняются, пока в установщике не выбрано, куда ставить систему.",
                    "Экран установщика открывается в dno-tool: окно «Установка с ISO» этого хоста "
                    "или кнопка экрана в редакторе разделов."],
                    ("Отмена", "Установить"), section=section) != 1:
                continue
            reply = self.core(section, "Запуск установки...", "install", iso=item["iso"],
                              lang="ru_RU" if lang == 0 else "en_US")
            self.install_wait(section, str(reply.get("id") or ""), item.get("label") or item.get("name") or "")
            return

    def install_wait(self, section: str, identifier: str, name: str) -> None:
        """Ход до kexec: ядро передаёт установщик, затем Recovery заменяется им. Esc - вернуться в меню."""
        start = time.monotonic()
        self.screen.timeout(1000)
        while True:
            self.header(section)
            self.put(2, 2, f"Установка {name}: dno-tool передаёт установщик", self.bright)
            self.put(4, 2, f"Состояние: {agent.status}")
            self.put(5, 2, f"Прошло: {duration_text(time.monotonic() - start)}")
            row = 7
            for line in agent.journal[-(self.h - 10):][::-1]:
                self.put(row, 2, line[: self.w - 4])
                row += 1
            self.put(self.h - 1, 0, "  Esc  В меню (установка продолжится)".ljust(self.w), self.bar)
            self.screen.refresh()
            if self.screen.getch() == 27:
                return
            if identifier:
                try:
                    agent.wait_reply(identifier + ":done", time.monotonic() + 0.01)
                except ValueError as error:
                    if "не ответил" not in str(error):
                        self.dialog("Установка не запущена", str(error).splitlines(), section=section)
                        return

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
            self.offline(section, "Образы хранятся на компьютере с dno-tool и передаются по сети, "
                                  "поэтому нужна связь с ним.")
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
            marked: list[bool] = [True] * len(parts)
            while True:
                if len(parts) == 1:
                    chosen = parts
                else:
                    picked = self.checklist(f"Какие разделы образа {item['name']} восстановить? Пробел - отметить "
                                            "или снять отметку, Enter - дальше", [image_part_text(p) for p in parts],
                                            marked, section=section, empty="Отметьте хотя бы один раздел")
                    if picked is None:
                        break
                    marked = [n in picked for n in range(len(parts))]
                    chosen = [parts[n] for n in picked]
                done = self.restore_target(item, chosen[0]) if len(chosen) == 1 else self.restore_many(item, chosen)
                if done:
                    return
                if len(parts) == 1:
                    break

    def pick_choice(self, what: str, choices: list[dict[str, Any]], recommended: str,
                    section: str) -> dict[str, Any] | None:
        """Куда восстановить раздел: варианты плана, недоступные - с причиной; None - Esc."""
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
                return None
            start = k
            if choices[k]["enabled"]:
                return choices[k]
            self.dialog("Этот вариант недоступен", [choices[k]["reason"] or "Выберите другой вариант"], section=section)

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
        choice = self.pick_choice(what, choices, plan.get("choice") or "", section)
        if choice is None:
            return False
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
        rows = plan.get("rows") or []
        if rows:
            lines.append(f"UUID: {uuid_text(rows[0])}. Ссылки /etc/fstab и загрузчика на раздел будут исправлены")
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
                              what=what, target=choice["text"], started=time.monotonic(), count=1)
        self.restore_progress()
        return True

    def restore_many(self, item: dict[str, Any], parts: list[dict[str, Any]]) -> bool:
        """Несколько разделов образа: план (место каждого раздела, Enter на строке - выбрать другое),
        подтверждение и запуск одним переносом; False - вернуться к отметкам разделов."""
        section = "Восстановление из образа"
        keys = [p["key"] for p in parts]
        names = {p["key"]: image_part_text(p) for p in parts}
        pins: dict[str, str] = {}
        start = len(keys)
        while True:
            plan = self.core(section, "Проверка дисков этого компьютера и вариантов...", "plan",
                             image=item["image"], keys=keys, choices=dict(pins))
            rows = plan.get("rows")
            if not isinstance(rows, list) or [r.get("key") for r in rows] != keys:
                raise ValueError("dno-tool на компьютере оператора восстанавливает только один раздел за раз: "
                                 "обновите dno-tool или отметьте один раздел")
            labels = []
            for row in rows:
                target = next((c["text"] for c in row["choices"] if c["value"] == row["choice"]), "")
                if not row["active"]:
                    target = "место не выбрано" + (f" ({row['reason']})" if row.get("reason") else "")
                labels.append(f"{names[row['key']]}   ->   {target}")
            labels.append("Восстановить отмеченные разделы")
            k = self.choose("План восстановления. Enter на разделе - выбрать, куда его восстановить", labels,
                            section=section, start=start)
            if k < 0:
                return False
            start = k
            if k < len(rows):
                row = rows[k]
                if not any(c["enabled"] for c in row["choices"]):
                    reasons = [f"{c['text']}: {c['reason']}" for c in row["choices"] if c.get("reason")]
                    self.dialog("Этот раздел некуда восстановить на этом компьютере",
                                [row.get("reason") or "Подходящего раздела или свободного места нет.", *reasons,
                                 "Снимите отметку раздела или освободите место в «Диски и разделы»."], section=section)
                    continue
                choice = self.pick_choice(names[row["key"]], row["choices"], row["choice"], section)
                if choice is not None:
                    pins[row["key"]] = choice["value"]
                continue
            missing = [names[r["key"]] + (f": {r['reason']}" if r.get("reason") else "") for r in rows if not r["active"]]
            if missing:
                self.dialog("Не для всех разделов выбрано место", [*missing,
                            "Выберите место (Enter на строке раздела) или снимите отметку раздела."], section=section)
                continue
            choices = {r["key"]: r["choice"] for r in rows}
            if choices != pins:
                # Закрепить и выбор плана: восстановление проверяет план со всеми закреплёнными местами.
                pins = dict(choices)
                checked = self.core(section, "Проверка выбранных вариантов...", "plan",
                                    image=item["image"], keys=keys, choices=dict(pins))
                if {r["key"]: r["choice"] for r in checked.get("rows") or []} != choices or not checked.get("active"):
                    self.dialog("План изменился", [checked.get("reason") or "Проверьте места разделов ещё раз."],
                                section=section)
                    continue
                plan, rows = checked, checked["rows"]
            if self.confirm_many(item, rows, names, int(plan.get("total") or 0)):
                break
        reply = self.core(section, "Запуск восстановления...", "restore", image=item["image"], keys=keys,
                          choices=choices, plan_hash=plan.get("plan_hash"))
        targets = [next((c["text"] for c in r["choices"] if c["value"] == r["choice"]), r["choice"]) for r in rows]
        what = plural(len(keys), "раздел", "раздела", "разделов")
        agent.record(f"Восстановление из образа {item['name']}: {what} -> {'; '.join(targets)}")
        self.restoring = dict(done=reply["id"] + ":done", total=int(reply.get("total") or plan.get("total") or 0),
                              name=item["name"], what=what, target="; ".join(targets), started=time.monotonic(),
                              count=len(keys))
        self.restore_progress()
        return True

    def confirm_many(self, item: dict[str, Any], rows: list[dict[str, Any]], names: dict[str, str], total: int) -> bool:
        section = "Восстановление из образа"
        lines = [f"Образ: {item['name']}, {created_text(item.get('created') or '')}, "
                 f"{item.get('host') or 'компьютер неизвестен'}", ""]
        effects = []
        for row in rows:
            target = next((c["text"] for c in row["choices"] if c["value"] == row["choice"]), row["choice"])
            lines.append(f"{names[row['key']]}")
            lines.append(f"    куда: {target}; {uuid_text(row)}")
            if row.get("mount"):
                lines.append(f"    подключение в системе: {row['mount']} (строка в /etc/fstab)")
            lines += [f"Внимание: {w}" for w in row.get("warnings") or []]
            effect = restore_effect(row["choice"])
            if effect not in effects:
                effects.append(effect)
        if total:
            lines += ["", f"Передать по сети: {model.size_text(total)}"]
        lines += ["", *effects,
                  "UUID разделов могут смениться: /etc/fstab и настройки загрузчика установленной системы будут "
                  "исправлены под новые UUID.",
                  "", "Не выключайте компьютер и не отключайте сеть до конца восстановления."]
        return self.dialog("Проверьте и подтвердите восстановление", lines, ("Отмена", "Восстановить"),
                           section=section) == 1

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
            done = "Разделы восстановлены" if job.get("count", 1) > 1 else "Раздел восстановлен"
            answer = self.dialog("Восстановление завершено", [
                f"{done} из образа {job['name']} за {took}.", f"Куда: {job['target']}", *notes,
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
