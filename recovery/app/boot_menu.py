"""Работа с UEFI в консоли."""

from __future__ import annotations

import re
import secrets
from typing import Any

import agent
from console import Back, Console
import remote_clone as host
from core.hosts.partitions import efi, model


def order_first(items: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Записи в порядке загрузки сначала, остальные после: номер в списке совпадает с местом в порядке."""
    return [x for x in items if x["in_order"]] + [x for x in items if not x["in_order"]]


def boot_state(info: dict[str, Any]) -> dict[str, Any]:
    """Желаемое состояние редактора UEFI по записям хоста: без изменений, в порядке BootOrder."""
    order = info.get("order") or []
    entries = sorted(info.get("entries") or [], key=lambda e: order.index(e["num"]) if e["in_order"] else len(order))
    items = [dict(key=e["num"], num=e["num"], label=(e.get("label") or "").strip(), device=e.get("device") or "",
                  file=e.get("file") or "", args=e.get("args") or "", active=bool(e.get("active")),
                  in_order=bool(e.get("in_order"))) for e in entries]
    return dict(entries=order_first(items), next=info.get("next") or "")


def entry_state(info: dict[str, Any], item: dict[str, Any]) -> str:
    """«новая» или «изменена» относительно записи хоста, иначе пусто."""
    current = next((e for e in info.get("entries") or [] if e["num"] == item["num"]), None) if item["num"] else None
    if current is None:
        return "новая"
    if item["label"] != (current.get("label") or "").strip() or item["args"] != (current.get("args") or ""):
        return "изменена"
    if current.get("kind") == "file" and (item["device"] != (current.get("device") or "")
                                          or item["file"].lower() != efi.normalize_file(current.get("file")).lower()):
        return "изменена"
    return ""


def entry_where(info: dict[str, Any], item: dict[str, Any]) -> str:
    if item["file"]:
        return f"{item['file']} на {item['device'] or 'неизвестном разделе'}"
    current = next((e for e in info.get("entries") or [] if e["num"] == item["num"]), {})
    return current.get("path_text") or ""


def entry_text(info: dict[str, Any], desired: dict[str, Any], item: dict[str, Any], failed: bool = False) -> str:
    """Строка списка редактора: номер записи, состояние, отметки, название и файл."""
    marks = []
    if item["num"] and item["num"] == info.get("current"):
        marks.append("текущая")
    if desired.get("next") == item["key"]:
        marks.append("один раз")
    if not item["in_order"]:
        marks.append("вне порядка")
    state = entry_state(info, item)
    if state:
        marks.append(state)
    if item["device"] and item["file"] and efi.file_state(info, item["device"], item["file"]) is False:
        marks.append("нет файла")
    if failed:
        marks.append("ошибка")
    num = item["num"] or "----"
    flag = "вкл " if item["active"] else "откл"
    text = f"Boot{num}  {flag}  {item['label']}"
    if marks:
        text += "  [" + ", ".join(marks) + "]"
    return text + "   " + entry_where(info, item)


def entry_title(info: dict[str, Any], item: dict[str, Any]) -> str:
    num = f"Boot{item['num']}" if item["num"] else "Новая запись"
    return f"{num} «{item['label']}»: {entry_where(info, item)}"


class BootMenu(Console):
    def firmware(self) -> None:
        """Редактор записей загрузки UEFI: порядок, следующая загрузка, создание, правка и удаление.

        Изменения копятся в желаемом состоянии (как у окна «Загрузка EFI»), efi.plan собирает из него
        шаги efibootmgr, а применяются они только после подтверждения списка."""
        info = self.boot_info()
        desired = boot_state(info)
        selected = 0
        while True:
            items = desired["entries"]
            plan = efi.plan(info, desired)
            failed = {e["key"] for e in plan["errors"]}
            options = [entry_text(info, desired, item, item["key"] in failed) for item in items]
            changes = len(plan["steps"])
            timeout = desired.get("timeout", info.get("timeout"))
            options += ["Добавить запись...", "Восстановить записи по файлам ESP",
                        "Задержка меню прошивки: " + ("не задана" if timeout is None else f"{timeout} с"),
                        f"Применить изменения ({changes})" if changes else "Применить изменения (нет изменений)",
                        "Перечитать записи (несохранённые изменения сбросятся)"]
            title = "Записи в порядке загрузки, Enter - действия с записью"
            if not info.get("writable"):
                title = info.get("write_reason") or "Записи только для просмотра"
            elif plan["errors"]:
                title = "Ошибка: " + plan["errors"][0]["text"]
            i = self.choose(title, options, start=selected)
            if i < 0:
                if changes and self.dialog(f"Изменений не применено: {changes}. Выйти без них?", plan["lines"],
                                           ("Вернуться к записям", "Выйти без применения")) != 1:
                    continue
                return
            selected = i
            extra = i - len(items)
            try:
                if extra < 0:
                    selected = self.boot_entry(info, desired, i)
                elif extra == 0:
                    selected = self.boot_add(info, desired)
                elif extra == 1:
                    result = efi.rebuild(info, desired)
                    desired["entries"] = order_first(result["entries"])
                    notes = list(result.get("notes") or [])
                    if result.get("changed"):
                        notes.append("Изменения попадут в NVRAM после «Применить изменения».")
                    self.dialog("Восстановление записей по файлам ESP",
                                notes or ["Исправлять нечего: записи совпадают с загрузчиками на разделах EFI."])
                elif extra == 2:
                    value = self.ask("Задержка меню прошивки, секунд (0 - 65535)",
                                     initial="" if timeout is None else str(timeout))
                    if not re.fullmatch("[0-9]{1,5}", value) or int(value) > 65535:
                        raise ValueError("Задержка - целое число от 0 до 65535")
                    desired["timeout"] = int(value)
                elif extra == 3:
                    if self.boot_apply(info, desired, plan):
                        info = self.boot_info()
                        desired = boot_state(info)
                else:
                    if changes and self.dialog(f"Сбросить неприменённые изменения ({changes}) и перечитать записи?",
                                               plan["lines"], ("Отмена", "Перечитать")) != 1:
                        continue
                    info = self.boot_info()
                    desired = boot_state(info)
                    selected = 0
            except Back:
                continue
            except (ValueError, model.ModelError) as error:
                self.dialog("Ошибка", str(error).splitlines() or ["Ошибка"])

    def boot_info(self) -> dict[str, Any]:
        info = efi.annotate(host.efi_inspect())
        if not info.get("supported"):
            raise ValueError(info.get("reason") or "Записи загрузки EFI недоступны")
        return info

    def boot_entry(self, info: dict[str, Any], desired: dict[str, Any], index: int) -> int:
        """Действия с одной записью; ответ - её новое место в списке (после удаления - соседняя)."""
        items = desired["entries"]
        current = {e["num"]: e for e in info["entries"]}.get(items[index]["num"])
        editable = current is None or current.get("kind") == "file"
        last = ""
        while True:
            item = items[index]
            ordered = sum(1 for x in items if x["in_order"])
            actions: list[tuple[str, str]] = []
            if item["in_order"]:
                if index > 0:
                    actions += [("up", "Выше в порядке загрузки"), ("first", "Первой в порядке загрузки")]
                if index < ordered - 1:
                    actions += [("down", "Ниже в порядке загрузки"), ("last", "Последней в порядке загрузки")]
                actions.append(("out", "Убрать из порядка загрузки (запись останется)"))
            else:
                actions.append(("in", "Вернуть в порядок загрузки (последней)"))
            actions.append(("active", "Отключить запись" if item["active"] else "Включить запись"))
            if desired.get("next") == item["key"]:
                actions.append(("next", "Отменить загрузку один раз"))
            else:
                actions.append(("next", "Загрузить один раз при следующем запуске (BootNext)"))
            if editable:
                actions += [("label", "Название: " + item["label"]),
                            ("file", "Файл загрузчика: " + (item["file"] or "не задан") + "   (обзор раздела)"),
                            ("device", "Раздел EFI: " + (item["device"] or "не задан")),
                            ("args", "Параметры загрузчика: " + (item["args"] or "нет"))]
            else:
                actions.append(("info", "Путь: " + (current.get("path_text") or "") + "   (правка недоступна)"))
            actions.append(("delete", "Удалить запись"))
            start = next((n for n, (code, _) in enumerate(actions) if code == last), 0)
            n = self.choose(entry_title(info, item), [text for _, text in actions], start=start)
            if n < 0:
                return index
            last = code = actions[n][0]
            try:
                done = self.boot_action(info, desired, index, code, current)
            except Back:
                continue
            except (ValueError, model.ModelError) as error:
                self.dialog("Ошибка", str(error).splitlines() or ["Ошибка"])
                continue
            if done is not None:
                return done
            index = desired["entries"].index(item)

    def boot_action(self, info: dict[str, Any], desired: dict[str, Any], index: int, code: str,
                    current: dict[str, Any] | None) -> int | None:
        """Одно действие с записью; ответ - место в списке, если меню записи нужно закрыть (удаление)."""
        items = desired["entries"]
        item = items[index]
        if code in ("up", "down", "first", "last", "out", "in"):
            entry = items.pop(index)
            ordered = sum(1 for x in items if x["in_order"])
            index = {"up": index - 1, "down": index + 1, "first": 0, "last": ordered,
                     "out": ordered, "in": ordered}[code]
            entry["in_order"] = code != "out"
            items.insert(index, entry)
        elif code == "active":
            item["active"] = not item["active"]
        elif code == "next":
            desired["next"] = "" if desired.get("next") == item["key"] else item["key"]
        elif code == "label":
            item["label"] = self.boot_label(item["label"])
        elif code == "file":
            esp = self.boot_esp(info, item["device"])
            item["device"], item["file"] = esp["device"], self.boot_loader(info, esp)
        elif code == "device":
            item["device"] = self.boot_esp(info, "", ask=True)["device"]
        elif code == "args":
            item["args"] = self.ask("Параметры загрузчика (ASCII, пусто - без параметров)", initial=item["args"])
        elif code == "info":
            self.dialog("Запись указывает не на файл раздела",
                        ["Путь: " + ((current or {}).get("path_text") or "неизвестен"), efi.OTHER_REASON])
        elif code == "delete":
            lines = [entry_where(info, item) or "Путь неизвестен"]
            if item["num"] and item["num"] == info.get("current"):
                lines.append("Внимание: с этой записи загружена текущая система.")
            lines.append("Запись удалится из NVRAM после «Применить изменения».")
            if self.dialog(f"Удалить запись «{item['label']}»?", lines, ("Отмена", "Удалить")) == 1:
                items.pop(index)
                if desired.get("next") == item["key"]:
                    desired["next"] = ""
                return min(index, max(0, len(items) - 1))
        return None

    def boot_add(self, info: dict[str, Any], desired: dict[str, Any]) -> int:
        """Новая запись: раздел EFI, загрузчик (найденный или из обзора папок), название."""
        esp = self.boot_esp(info, "", ask=True)
        path = self.boot_loader(info, esp)
        found = next((x for x in efi.loaders(esp, info.get("arch") or "") if x["file"].lower() == path.lower()), None)
        folder = path.strip("\\").split("\\")
        label = self.boot_label(found["label"] if found else (folder[-2] if len(folder) > 1 else folder[-1]))
        items = desired["entries"]
        keys = {x["key"] for x in items}
        key = next(f"new{n}" for n in range(1, len(keys) + 2) if f"new{n}" not in keys)
        position = sum(1 for x in items if x["in_order"])
        items.insert(position, dict(key=key, num="", label=label, device=esp["device"], file=path, args="",
                                    active=True, in_order=True))
        return position

    def boot_label(self, value: str) -> str:
        error = ""
        while True:
            value = self.ask("Название записи в меню прошивки", error=error, initial=value)
            if value and len(value) <= efi.LABEL_MAX:
                return value
            error = f"Название - от 1 до {efi.LABEL_MAX} символов"

    def boot_esp(self, info: dict[str, Any], device: str, ask: bool = False) -> dict[str, Any]:
        """Раздел EFI записи; при нескольких разделах (или ask) - выбор из списка."""
        esps = info.get("esps") or []
        if not esps:
            raise ValueError("Разделов EFI не найдено")
        same = next((e for e in esps if e["device"] == device), None)
        if same is not None and not ask:
            return same
        if len(esps) == 1:
            return esps[0]
        labels = [f"{e['device']}   {e.get('fstype') or 'без ФС'}   {e.get('label') or ''}   "
                  f"{model.size_text(e.get('size') or 0)}" + (f"   ({e['error']})" if e.get("error") else "")
                  for e in esps]
        i = self.choose("Раздел EFI", labels)
        if i < 0:
            raise Back
        return esps[i]

    def boot_loader(self, info: dict[str, Any], esp: dict[str, Any]) -> str:
        """Файл загрузчика на разделе: найденные загрузчики ОС, резервный EFI/BOOT или обзор папок."""
        if esp.get("error"):
            raise ValueError(f"{esp['device']}: {esp['error']}")
        found = efi.loaders(esp, info.get("arch") or "")
        suffix = efi.ARCH.get(info.get("arch") or "", "x64")
        fallback = f"\\EFI\\BOOT\\BOOT{suffix.upper()}.EFI"
        paths = {str(f.get("path") or "").lower(): str(f.get("path")) for f in esp.get("files") or []}
        choices = [(x["file"], f"{x['label']}   {x['file']}") for x in found]
        if fallback.lower() in paths:
            choices.append((paths[fallback.lower()], f"Резервный загрузчик   {paths[fallback.lower()]}"))
        options = [text for _, text in choices] + ["Обзор папок раздела..."]
        i = self.choose(f"Загрузчик на {esp['device']}", options) if choices else len(choices)
        if i < 0:
            raise Back
        if i < len(choices):
            return choices[i][0]
        if esp.get("truncated"):
            return "\\" + self.browse(esp["device"], ".efi").replace("/", "\\")
        return self.browse_esp(esp)

    def browse_esp(self, esp: dict[str, Any]) -> str:
        """Обзор папок раздела EFI по списку файлов анализа (без подключения): папки и файлы .efi."""
        files = {str(f.get("path") or ""): int(f.get("size") or 0) for f in esp.get("files") or []}
        rel: list[str] = []
        while True:
            depth = len(rel)
            dirs: dict[str, str] = {}
            loaders: list[tuple[str, str]] = []
            for path, size in files.items():
                parts = path.strip("\\").split("\\")
                if len(parts) <= depth or [p.lower() for p in parts[:depth]] != [p.lower() for p in rel]:
                    continue
                if len(parts) > depth + 1:
                    dirs.setdefault(parts[depth].lower(), parts[depth])
                elif parts[depth].lower().endswith(".efi"):
                    loaders.append((path, f"{parts[depth]}   {model.size_text(size)}"))
            names = sorted(dirs.values(), key=str.lower)
            loaders.sort(key=lambda x: x[0].lower())
            up = [".. (на уровень выше)"] if rel else []
            options = up + [name + "/" for name in names] + [text for _, text in loaders]
            where = "\\".join(rel)
            title = f"{esp['device']}:\\{where}   папки и файлы .efi"
            i = self.choose(title, options)
            if i < 0 or (up and i == 0):
                if not rel:
                    raise Back
                rel.pop()
                continue
            i -= len(up)
            if i < len(names):
                rel.append(names[i])
                continue
            return loaders[i - len(names)][0]

    def boot_apply(self, info: dict[str, Any], desired: dict[str, Any], plan: dict[str, Any]) -> bool:
        """Подтверждение и выполнение шагов; True - записи хоста изменились (их нужно перечитать)."""
        if not plan["steps"]:
            raise ValueError("Изменений нет")
        if not plan["ok"]:
            self.dialog("Изменения нельзя применить", [e["text"] for e in plan["errors"]])
            return False
        lines = [*plan["lines"], *("Внимание: " + w for w in plan["warnings"])]
        if self.dialog("Применить изменения UEFI? Будут выполнены шаги:", lines, ("Отмена", "Применить")) != 1:
            return False
        if efi.fingerprint(host.efi_inspect()) != efi.fingerprint(info):
            raise ValueError("Записи UEFI изменились: перечитайте их")
        try:
            host.efi_apply(dict(op=secrets.token_hex(8), steps=plan["steps"]))
        except Exception as error:
            agent.record("UEFI: " + str(error))
            self.dialog("Ошибка. Выполненные шаги остались, записи будут перечитаны",
                        str(error).splitlines() or ["Ошибка"])
            return True
        for line in plan["lines"]:
            agent.record("UEFI: " + line)
        self.dialog("Изменения UEFI применены", plan["lines"])
        return True
