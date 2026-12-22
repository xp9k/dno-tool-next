"""Меню GRUB установленной системы в консоли."""

from __future__ import annotations

from typing import Any

import agent
from console import Back, Console
import remote_clone as host
from core.hosts.partitions import grub, model

SECTION = "Меню GRUB"
STYLES = tuple(grub.STYLES)


def timeout_text(value: int | None) -> str:
    return "неизвестно" if value is None else "до выбора пункта" if value < 0 else f"{value} с"


class GrubMenu(Console):
    def grub(self) -> None:
        """Настройки меню GRUB: изменения копятся и записываются только после подтверждения списка, как у записей
        UEFI. Пересборка меню и возврат копии - отдельные действия: они заменяют меню целиком."""
        root = self.grub_system()
        info = self.grub_info(root)
        want = grub.desired(grub.state(info))
        code = ""
        while True:
            now = grub.state(info)
            plan = grub.plan(info, want)
            changes = len(plan["lines"])
            items = self.grub_items(info, now, want, changes)
            title = now["general"] or (("Ошибка: " + plan["errors"][0]) if plan["errors"] else root["name"])
            start = next((n for n, (key, _) in enumerate(items) if key == code), 0)
            i = self.choose(title, [text for _, text in items], section=SECTION, start=start)
            if i < 0:
                if changes and self.dialog(f"Изменений не применено: {changes}. Выйти без них?", plan["lines"],
                                           ("Вернуться к настройкам", "Выйти без применения"), section=SECTION) != 1:
                    continue
                return
            code = items[i][0]
            try:
                if code in now["locked"] and not (code == "next" and want["next_set"]):
                    raise ValueError(now["locked"][code])
                if code in ("rebuild", "restore") and changes:
                    raise ValueError("Сначала примените изменения или сбросьте их: «Перечитать настройки»")
                if code == "reread" and changes and self.dialog(
                        f"Сбросить неприменённые изменения ({changes})?", plan["lines"], ("Отмена", "Перечитать"),
                        section=SECTION) != 1:
                    continue
                if {"apply": lambda: self.grub_apply(info, plan), "rebuild": lambda: self.grub_rebuild(info),
                        "restore": lambda: self.grub_restore(info), "reread": lambda: True}.get(
                        code, lambda: self.grub_edit(code, now, want))():
                    info = self.grub_info(root)
                    want = grub.desired(grub.state(info))
            except Back:
                continue
            except (ValueError, model.ModelError, host.OpError) as error:
                self.dialog("Ошибка", str(error).splitlines() or ["Ошибка"], section=SECTION)

    def grub_wait(self, text: str) -> None:
        self.header(SECTION)
        self.line(2, text)
        self.screen.refresh()

    def grub_system(self) -> dict[str, Any]:
        """Система, меню которой правится; из нескольких - выбор."""
        self.grub_wait("Поиск установленных систем...")
        found = host.grub_systems()
        systems = found["systems"]
        if not systems:
            skipped = ", ".join(found["skipped"])
            raise ValueError("Установленная система Linux не найдена"
                             + (f". Разделы, которые Recovery не открывает: {skipped}" if skipped else ""))
        i = 0
        if len(systems) > 1:
            i = self.choose("Система, меню GRUB которой нужно изменить",
                            [f"{s['name']}   {s['device']}" + (f"   подтом {s['subvol']}" if s["subvol"] else "")
                             for s in systems], section=SECTION)
            if i < 0:
                raise Back
        if systems[i]["reason"]:
            raise ValueError(systems[i]["reason"])
        return systems[i]

    def grub_info(self, root: dict[str, Any]) -> dict[str, Any]:
        self.grub_wait("Чтение настроек GRUB...")
        return host.grub_read(root)

    @staticmethod
    def grub_items(info: dict[str, Any], now: dict[str, Any], want: dict[str, Any],
                   changes: int) -> list[tuple[str, str]]:
        entries, locked = now["entries"], now["locked"]
        values = [("default", "Пункт по умолчанию", grub.entry_name(entries, want["default"])),
                  ("style", "Меню при загрузке", grub.STYLES.get(want["style"], "неизвестно")),
                  ("timeout", "Время ожидания", timeout_text(want["timeout"])),
                  ("params", "Параметры ядра", " ".join(want["params"]) or "нет"),
                  ("next", "Загрузить один раз", grub.entry_name(entries, want["next"]))]
        # Вид меню и время ожидания GRUB хранит вместе, причина недоступности у них общая.
        if "timeout" in locked:
            locked["style"] = locked["timeout"]
        items = [(key, f"{name}: " + ("недоступно" if key in locked and not (key == "next" and want["next_set"])
                                      else value)) for key, name, value in values]
        return items + [
            ("apply", f"Применить изменения ({changes})" if changes else "Применить изменения (нет изменений)"),
            ("rebuild", "Пересобрать меню по установленным ядрам..."),
            ("restore", f"Вернуть прежние настройки (копий: {len(info['copies'])})..."),
            ("reread", "Перечитать настройки (несохранённые изменения сбросятся)")]

    def grub_edit(self, code: str, now: dict[str, Any], want: dict[str, Any]) -> None:
        """Одно значение желаемого состояния."""
        entries = now["entries"]
        names = [" > ".join(e["path"]) for e in entries]
        refs = [e["ref"] for e in entries]
        if code == "default":
            i = self.choose("Пункт по умолчанию", names, section=SECTION,
                            start=refs.index(want["default"]) if want["default"] in refs else 0)
            if i >= 0:
                want["default"] = refs[i]
        elif code == "next":
            # Отмену оставляем и там, где новую отметку ставить нельзя.
            choices = [] if "next" in now["locked"] else refs
            i = self.choose("Загрузить один раз при следующем запуске", ["Не загружать"] + names[:len(choices)],
                            section=SECTION, start=choices.index(want["next"]) + 1 if want["next"] in choices else 0)
            if i >= 0:
                want.update(next=choices[i - 1] if i else "", next_set=bool(i))
        elif code == "style":
            i = self.choose("Меню при загрузке", list(grub.STYLES.values()), section=SECTION,
                            start=STYLES.index(want["style"]))
            if i >= 0:
                want["style"] = STYLES[i]
        elif code == "timeout":
            value = self.ask(f"Время ожидания, секунд (0 - {grub.TIMEOUT_MAX}, -1 - ждать выбора)",
                             initial=str(want["timeout"]))
            if value != "-1" and not (value.isascii() and value.isdigit() and int(value) <= grub.TIMEOUT_MAX):
                raise ValueError(f"Время ожидания - от 0 до {grub.TIMEOUT_MAX} секунд, -1 - ждать выбора")
            want["timeout"] = int(value)
        elif code == "params":
            self.grub_params(want)

    def grub_params(self, want: dict[str, Any]) -> None:
        """Параметры ядра по одному: добавление, правка, удаление."""
        selected = 0
        while True:
            params = want["params"]
            i = self.choose("Параметры ядра, Enter - изменить или удалить", params + ["Добавить параметр..."],
                            section=SECTION, start=selected)
            if i < 0:
                return
            selected = i
            try:
                if i < len(params):
                    action = self.choose(params[i], ["Изменить", "Удалить"], section=SECTION)
                    if action == 1:
                        want["params"] = [p for p in params if p != params[i]]
                    if action != 0:
                        continue
                old = params[i] if i < len(params) else ""
                new = grub.check_param(self.ask("Параметр ядра, например nomodeset", initial=old))
                if new in params and new != old:
                    raise ValueError(f"Параметр {new} уже есть")
                want["params"] = [new if p == old else p for p in params] if old else params + [new]
            except Back:
                continue
            except (ValueError, model.ModelError) as error:
                self.dialog("Ошибка", [str(error)], section=SECTION)

    def grub_apply(self, info: dict[str, Any], plan: dict[str, Any]) -> bool:
        if plan["errors"]:
            raise ValueError("\n".join(plan["errors"]))
        if not plan["lines"]:
            raise ValueError("Изменений нет")
        return self.grub_save(info, plan["files"], "Применить изменения меню GRUB?", plan["lines"], plan["warnings"],
                              "Изменение настроек")

    def grub_rebuild(self, info: dict[str, Any]) -> bool:
        """Новое меню от генератора самой системы; на диск - только после проверки и подтверждения."""
        if not info["mkconfig"]:
            raise ValueError("В системе нет grub2-mkconfig")
        self.grub_wait("Сборка меню программой системы, это может занять несколько минут...")
        text = grub.keep_once(info["files"]["cfg"], host.grub_generate(info["root"])["text"])
        return self.grub_replace(info, {"cfg": text}, "Записать новое меню GRUB?", "Пересборка меню")

    def grub_restore(self, info: dict[str, Any]) -> bool:
        copies = info["copies"]
        if not copies:
            raise ValueError("Копий ещё нет: они появляются при каждой записи настроек из консоли")
        i = self.choose("Настройки, которые были до изменения", [f"{c['time']}   {c['title']}" for c in copies],
                        section=SECTION)
        if i < 0:
            return False
        self.grub_wait("Чтение копии...")
        files = host.grub_copy(info["root"], copies[i]["id"])
        return self.grub_replace(info, files, f"Вернуть настройки GRUB от {copies[i]['time']}?", "Возврат копии")

    def grub_replace(self, info: dict[str, Any], files: dict[str, Any], question: str, title: str) -> bool:
        """Меню целиком: проверить, показать отличия от нынешнего и записать."""
        files = {name: text for name, text in files.items() if text != info["files"].get(name)}
        if not files:
            self.dialog("Изменений нет", ["Настройки GRUB уже такие."], section=SECTION)
            return False
        checked = grub.verify(info, dict(info["files"], **files))
        if checked["errors"]:
            self.dialog("Ошибка: с этим меню система не загрузится, оно не записано", checked["errors"],
                        section=SECTION)
            return False
        difference = grub.compare(info, files)
        return self.grub_save(info, files, question, difference["lines"] or ["Пункты и параметры ядра прежние."],
                              difference["warnings"] + checked["warnings"], title)

    def grub_save(self, info: dict[str, Any], files: dict[str, Any], question: str, lines: list[str],
                  warnings: list[str], title: str) -> bool:
        """Подтверждение и запись; True - настройки нужно перечитать."""
        if self.dialog(question, [*("Внимание: " + w for w in warnings), *lines], ("Отмена", "Записать"),
                       section=SECTION) != 1:
            return False
        self.grub_wait("Запись настроек GRUB...")
        try:
            host.grub_write(info["root"], files, info["files"], title)
        except Exception as error:
            agent.record("GRUB: " + str(error))
            self.dialog("Ошибка записи настроек GRUB, они будут перечитаны", str(error).splitlines() or ["Ошибка"],
                        section=SECTION)
            return True
        for line in lines:
            agent.record("GRUB: " + line)
        self.dialog("Настройки GRUB записаны", [*lines, "Прежние настройки сохранены копией."], section=SECTION)
        return True
