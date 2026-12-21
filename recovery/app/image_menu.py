"""Образы в консоли: сохранение дисков на сервер, восстановление и установка с ISO."""

from __future__ import annotations

import re
import time
from typing import Any

import agent
import remote_clone as host
from console import BACK_KEYS, Back, Console, journal_rows
from core.hosts.partitions import model


# Диск назначения больше диска образа не меньше чем на столько байт: предлагается выравнивание.
ALIGN_MIN = 256 * 1024 * 1024
ALIGN_CHOICES = (("keep", "Оставить свободным: разделы как в образе, место в конце диска не используется"),
                 ("last", "Растянуть последний раздел до конца диска"),
                 ("spread", "Распределить место между разделами данных пропорционально их размеру"))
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


def what_short(part: dict[str, Any]) -> str:
    """Раздел образа коротко: точка подключения или роль и прежнее имя устройства."""
    name = part.get("mount") or ROLE_TEXT.get(part.get("role") or "") or part.get("label") or "раздел данных"
    return f"{name} ({short_device(part['path'])})" if part.get("path") else name


def whole_text(disk: dict[str, Any], parts: list[dict[str, Any]]) -> str:
    """Пункт «диск образа целиком»: диск, число разделов, размер (на диске этого компьютера - новая разметка)."""
    count = sum(1 for p in parts if p.get("disk") == disk["path"])
    return (f"Весь диск {disk['path']}: {plural(count, 'раздел', 'раздела', 'разделов')}, "
            f"{model.size_text(disk.get('size') or 0)}, с новой разметкой")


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


def restore_summary(choices: list[str]) -> str:
    """Неизменяемая часть экрана, всегда видимая над прокручиваемым планом."""
    replace, merge, create = [], [], []
    for choice in choices:
        kind, _, target = choice.partition(":")
        if kind == "free":
            create.append(target.rpartition(":")[0])
        elif kind == "merge":
            merge.append(target)
        else:
            replace.append(target or choice)
    return "  ".join(label + ", ".join(items) for label, items in (
        ("Будут стёрты: ", replace), ("Запись поверх файлов: ", merge),
        ("Новые разделы на ", create)) if items)


def short_device(path: str) -> str:
    return path.rsplit("/", 1)[-1]


def target_part(value: str, disks: list[dict[str, Any]]) -> tuple[dict[str, Any] | None, dict[str, Any] | None]:
    """Диск и место на нём по значению варианта плана (replace:, merge:, free:<диск>:<начало>)."""
    kind, _, ref = value.partition(":")
    if kind == "free":
        path, _, origin = ref.rpartition(":")
        disk = next((d for d in disks if d.get("path") == path), None)
        region = next((r for r in (disk or {}).get("free") or [] if str(r.get("start")) == origin), None)
        return disk, region
    for disk in disks:
        for part in disk.get("partitions") or []:
            if part.get("path") == ref:
                return disk, part
    return None, None


def part_brief(part: dict[str, Any]) -> str:
    """sda3  ext4  «root»  100 ГиБ."""
    bits = [short_device(part.get("path") or ""), part.get("fstype") or "без ФС"]
    if part.get("label"):
        bits.append(f"«{part['label']}»")
    bits.append(model.size_text(part.get("size") or 0))
    return "  ".join(bits)


def choice_label(choice: dict[str, Any], disks: list[dict[str, Any]]) -> str:
    """Строка варианта места: сначала действие, затем место. Без разметки этого компьютера - текст ядра."""
    value = str(choice.get("value") or "")
    kind = value.split(":", 1)[0]
    disk, place = target_part(value, disks)
    if disk is None or place is None:
        return str(choice.get("text") or value)
    if kind == "free":
        return f"Новый раздел          свободное место на {short_device(disk['path'])}, {model.size_text(place['size'])}"
    action = "Добавить файлы в     " if kind == "merge" else "Стереть и заменить   "
    return f"{action} {part_brief(place)}"


def target_text(row: dict[str, Any], disks: list[dict[str, Any]]) -> str:
    """Куда пойдёт раздел образа - коротко, для плана и хода."""
    value = str(row.get("choice") or "")
    kind = value.split(":", 1)[0]
    disk, place = target_part(value, disks)
    if disk is None or place is None:
        return next((c["text"] for c in row.get("choices") or [] if c["value"] == value), value)
    if kind == "free":
        return f"новый раздел на {short_device(disk['path'])}"
    return f"{short_device(place['path'])} ({'файлы добавятся' if kind == 'merge' else 'заменить'})"


class ImageMenu(Console):
    def local_disks(self) -> list[dict[str, Any]]:
        """Разметка этого компьютера для подписей и схемы; не прочиталась - пусто."""
        self.header("Чтение дисков")
        self.put(2, 2, "Чтение разметки этого компьютера...", self.bright)
        self.screen.refresh()
        try:
            with agent.lock:
                return host.inspect().get("disks") or []
        except (OSError, ValueError, KeyError, host.OpError) as error:
            agent.record(f"Разметка не прочитана: {error}")
            return []

    def disk_map(self, row: int, width: int, disk: dict[str, Any], marks: dict[int, str]) -> None:
        """Схема диска в три строки: название, разделы в масштабе и подписи отмеченных мест.

        marks: начало раздела или свободной области -> знак, которым отмечено это место."""
        parts = [dict(start=p["start"], size=p["size"], name=short_device(p.get("path") or ""), fs=p.get("fstype"))
                 for p in disk.get("partitions") or [] if not p.get("extended")]
        parts += [dict(start=r["start"], size=r["size"], name="свободно", free=True) for r in disk.get("free") or []]
        parts.sort(key=lambda p: p["start"])
        if not parts:
            return
        serial = str(disk.get("serial") or "")
        identity = f"  S/N ...{serial[-6:]}" if serial else ""
        self.put(row, 2, f"Диск {disk.get('path')}  {model.size_text(disk.get('size') or 0)}{identity}  "
                         f"{disk.get('model') or ''}", self.accent)
        room = width - len(parts) - 1
        total = sum(p["size"] for p in parts) or 1
        texts = [f"{marks[p['start']]} {p['name']}" if p["start"] in marks else p["name"] for p in parts]
        # Отмеченное место всегда вмещает свой знак и имя: уже делаются самые широкие прочие.
        least = [len(text) if p["start"] in marks else 4 for p, text in zip(parts, texts)]
        widths = [max(low, p["size"] * room // total) for p, low in zip(parts, least)]
        while sum(widths) > room:
            spare = [n for n, (cells, low) in enumerate(zip(widths, least)) if cells > low]
            if not spare:
                break
            widths[max(spare, key=widths.__getitem__)] -= 1
        x = 2
        self.put(row + 1, x, "│", self.accent)
        x += 1
        for part, cells, text in zip(parts, widths, texts):
            fill = "·" if part.get("free") else " "
            marked = part["start"] in marks
            style = self.title if marked else 0
            if hasattr(self.screen, "canvas"):
                fs = "selected" if marked else "free" if part.get("free") else part.get("fs") or ""
                style = 10 + x
                self.screen.canvas.styles[style] = "part:" + fs
                if fs and fs not in ("selected", "free") and len(text)+len(fs)+2 <= cells:
                    text += "  " + fs
            self.put(row + 1, x, text[:cells].center(cells, fill), style, cells)
            x += cells
            self.put(row + 1, x, "│", self.accent)
            x += 1

    def confirm_map(self, choices: list[str], disks: list[dict[str, Any]]) -> Any:
        """Для плана на одном диске показываем все отмеченные места прямо над подробностями."""
        disk = None
        marks = {}
        for n, value in enumerate(choices, 1):
            target, place = target_part(value, disks)
            if not target or not place or "start" not in place or (disk and target is not disk):
                return None
            disk = target
            marks[place["start"]] = str(n)
        if not disk:
            return None
        return lambda row, width: self.disk_map(row, width, disk, marks)

    def map_preview(self, choice: str, disks: list[dict[str, Any]], others: dict[str, str] | None = None) -> Any:
        """preview для choose: схема диска с местом choice; others - остальные места плана и их номера."""
        def draw(row: int, width: int) -> None:
            disk, place = target_part(choice, disks)
            if disk is None or place is None:
                return
            marks = {}
            for value, number in (others or {}).items():
                other, spot = target_part(value, disks)
                if other is disk and spot is not None:
                    marks[spot["start"]] = number
            marks[place["start"]] = (others or {}).get(choice) or ">>"
            self.disk_map(row, width, disk, marks)
            caption = {"free": "Остальные разделы не меняются",
                       "merge": "Файлы добавятся, остальные файлы раздела останутся"}.get(
                choice.split(":", 1)[0], "Всё содержимое этого раздела будет удалено")
            self.put(row + 2, 2, caption, self.warn if choice.startswith("replace") else self.good)

        return draw

    def core(self, title: str, text: str, kind: str, **data: Any) -> dict[str, Any]:
        """Запрос к ядру с экраном ожидания; Esc отменяет ожидание (Back)."""
        self.header(title)
        self.put(2, 2, text, self.bright)
        self.put(4, 2, "Ожидание ответа...")
        self.put(self.h - 1, 0, "  Esc  Отмена".ljust(self.w), self.bar)
        self.screen.refresh()
        self.screen.timeout(0)
        pressed = []

        def cancel() -> bool:
            if self.screen.getch() in BACK_KEYS:
                pressed.append(True)
            return bool(pressed)

        try:
            if kind == "verify":
                return agent.ask_core(kind, data, timeout=7200, cancel=cancel)
            return agent.ask_core(kind, data, cancel=cancel)
        except ValueError:
            if pressed:
                raise Back from None
            raise
        finally:
            self.screen.timeout(1000)

    def offline(self, section: str, why: str) -> None:
        """Связи с ядром нет: Recovery подключается сам, оператору остаётся проверить сеть."""
        self.dialog("Нет связи с сервером", [
            why,
            f"Recovery подключается к серверу сам по адресу из профиля. Сейчас: {agent.status}.",
            "Проверьте сеть (F2) и что сервер включён.",
            "Когда связь появится (вверху экрана «Сервер на связи»), откройте этот пункт снова."],
            ("Назад",), section=section)

    def install_network(self) -> None:
        """Установка системы с ISO из хранилища сервера: установщик загружается в память по сети."""
        section = "Установка с сервера"
        if not agent.connected.is_set():
            self.offline(section, "Образы ISO хранятся на сервере, установщик передаётся по сети.")
            return
        agent.console = True
        try:
            self._install_network(section)
        finally:
            agent.console = False

    def _install_network(self, section: str) -> None:
        catalog = self.core(section, "Запрос списка образов ISO...", "iso_catalog")
        items = catalog.get("items") or []
        if not items:
            self.dialog("Образов ISO нет", [
                "В папке образов ISO на сервере нет ни одного файла .iso.",
                f"Положите образ МОС в папку на сервере: {catalog.get('directory') or 'не задана'}",
                "(на сервере: «Настройки ядра» > «Recovery» > «Образы ISO»)."], section=section)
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
            mode = self.choose("Как загрузить установщик?", [
                "Установщик с экраном на сервере (VNC): установку ведёт оператор в программе",
                "Прямая загрузка ISO: установку ведёт человек за этим компьютером"], section=section)
            if mode < 0:
                continue
            screen = mode == 0
            if self.dialog("Установить систему?", [
                    f"Образ: {item.get('label') or item.get('name')} ({item.get('iso')})",
                    "Recovery загрузит установщик в память по сети и передаст ему управление (kexec).",
                    "Диски не меняются, пока в установщике не выбрано, куда ставить систему.",
                    *(["Экран установщика открывается на сервере: окно «Установка с ISO» этого компьютера "
                       "или кнопка экрана в редакторе разделов."] if screen else
                      ["Установщик запускается как с обычного ISO, без экрана на сервере: продолжайте установку "
                       "на экране этого компьютера."])],
                    ("Отмена", "Установить"), section=section) != 1:
                continue
            reply = self.core(section, "Запуск установки...", "install", iso=item["iso"],
                              lang="ru_RU" if lang == 0 else "en_US", screen=screen)
            self.install_wait(section, str(reply.get("id") or ""), item.get("label") or item.get("name") or "")
            return

    def install_wait(self, section: str, identifier: str, name: str) -> None:
        """Ход до kexec: ядро передаёт установщик, затем Recovery заменяется им. Esc - вернуться в меню."""
        start = time.monotonic()
        self.screen.timeout(1000)
        while True:
            self.header(section)
            self.put(2, 2, f"Установка {name}: передача установщика", self.bright)
            self.put(4, 2, f"Состояние: {agent.status}")
            self.put(5, 2, f"Прошло: {duration_text(time.monotonic() - start)}")
            for row, line in enumerate(journal_rows(agent.journal, self.w - 4, self.h - 10), 7):
                self.put(row, 2, line, 0, self.w - 4)
            self.put(self.h - 1, 0, "  Esc  В меню (установка продолжится)".ljust(self.w), self.bar)
            self.screen.refresh()
            if self.screen.getch() in BACK_KEYS:
                return
            if identifier:
                try:
                    agent.wait_reply(identifier + ":done", time.monotonic() + 0.01)
                except ValueError as error:
                    if "не ответил" not in str(error):
                        self.dialog("Установка не запущена", str(error).splitlines(), section=section)
                        return

    def images(self) -> None:
        n = self.choose("Образы и копирование", ["Восстановить из образа на сервере",
                                                 "Сохранить диски или разделы в образ на сервер",
                                                 "Поблочная копия раздела на другой диск",
                                                 "Проверить целостность образа на сервере",
                                                 "Скопировать файл с раздела на USB"])
        if n in (0, 1, 3):
            agent.console = True
            try:
                if n == 3:
                    self.verify_image()
                elif n == 0:
                    self.restore()
                else:
                    self.save()
            finally:
                agent.console = False
        elif n in (2, 4):
            if not agent.lock.acquire(blocking=False):
                raise ValueError("Диск занят")
            try:
                if n == 4:
                    self.rescue_file()
                else:
                    self.clone()
            finally:
                agent.lock.release()

    def verify_image(self) -> None:
        """Отдельная проверка перед выбором назначения. Хост не получает содержимое архива."""
        section = "Проверка образа"
        items = self.core(section, "Запрос списка образов...", "catalog").get("items") or []
        index = self.choose("Выберите образ для проверки SHA-256", [image_text(it) for it in items], section=section)
        if index < 0:
            return
        item = items[index]
        result = self.core(section, "Сервер проверяет контрольные суммы всех разделов...", "verify", image=item["image"])
        self.dialog("Контрольные суммы совпадают", [item["name"], f"Проверено потоков: {result['count']}",
                                                    f"Объём: {model.size_text(result['total'])}"], section=section)

    # ------------------------------------------------------------------ сохранение

    def save(self) -> None:
        """Образ дисков этого компьютера на сервере: отметки в дереве, имя, подтверждение, ход."""
        section = "Сохранение в образ"
        if not agent.connected.is_set():
            self.offline(section, "Образы сохраняются на сервере и передаются по сети, поэтому нужна связь с ним.")
            return
        disks = [d for d in self.local_disks()
                 if any(not p.get("extended") for p in d.get("partitions") or [])]
        if not disks:
            self.dialog("Нечего сохранять", ["Дисков с разделами не найдено."], section=section)
            return
        partitions = [[p for p in d["partitions"] if not p.get("extended")] for d in disks]
        groups = []
        for disk, parts in zip(disks, partitions):
            head = f"{disk['path']}   {model.size_text(disk.get('size') or 0)}   {disk.get('model') or ''}".rstrip()
            items = []
            for part in parts:
                text = part_brief(part)
                used = part.get("used")
                if isinstance(used, int) and used > 0:
                    text += f"   занято {model.size_text(used)}"
                items.append(dict(text=text, enabled=bool(part.get("available") or part.get("swap")),
                                  reason=part.get("reason") or ""))
            groups.append((head, items))

        def volume(marked: set[tuple[int, int]]) -> str:
            bytes_ = sum(int(partitions[g][i].get("used") or 0) for g, i in marked)
            return f"Отмечено разделов: {len(marked)}, данных {model.size_text(bytes_)}"

        while True:
            marked = self.tree_checklist("Что сохранить? Пробел на диске отмечает его целиком, на разделе - один "
                                         "раздел", groups, section=section, total=volume)
            if marked is None:
                return
            whole, keys, items_, lines = [], [], [], []
            for g, disk in enumerate(disks):
                chosen = [i for i in range(len(partitions[g])) if (g, i) in marked]
                if not chosen:
                    continue
                full = set(chosen) == {i for i, item in enumerate(groups[g][1]) if item["enabled"]}
                if full:
                    whole.append(disk["path"])
                    lines.append(f"{disk['path']} - диск целиком")
                for i in chosen:
                    part = partitions[g][i]
                    if not full:
                        keys.append(part["key"])
                    lines.append(f"    {groups[g][1][i]['text']}")
                    if part.get("available"):
                        items_.append(dict(key=part["key"], title=part_brief(part),
                                           total=int(part.get("used") or part.get("size") or 0)))
            if not items_:
                self.dialog("Нечего сохранять", ["Отмечена только подкачка: отметьте раздел с данными."],
                            section=section)
                continue
            try:
                name = self.ask("Имя образа (пусто - имя компьютера, диски и время)")
            except Back:
                continue
            total = sum(i["total"] for i in items_)
            lines += ["", f"Данных: {model.size_text(total)}, в образе обычно меньше за счёт сжатия",
                      "Диски этого компьютера не изменяются. Не выключайте его до конца сохранения."]
            if self.dialog("Сохранить образ на сервер?", lines, ("Отмена", "Сохранить"), section=section) == 1:
                break
        self.start_job("save", section, items_)
        reply = self.core(section, "Запуск сохранения...", "save", disks=whole, keys=keys, name=name)
        agent.record(f"Сохранение в образ {reply.get('file')}: {model.size_text(total)}")
        self.job.update(done=reply["id"] + ":done", name=reply.get("file") or name, total=total)
        self.job_progress()

    # ------------------------------------------------------------------ восстановление

    def restore(self) -> None:
        """Восстановление разделов из хранилища образов: образ, разделы, места, подтверждение, ход."""
        section = "Восстановление из образа"
        if not agent.connected.is_set():
            self.offline(section, "Образы хранятся на сервере и передаются по сети, поэтому нужна связь с ним.")
            return
        catalog = self.core(section, "Запрос списка образов...", "catalog")
        items = catalog.get("items") or []
        if not items:
            self.dialog("Образов пока нет", [
                "В хранилище образов на сервере нет ни одного образа раздела.",
                "Образ создаётся пунктом «Сохранить диски или разделы в образ» этой консоли или на сервере "
                "в редакторе разделов («Сохранить в образ»).",
                f"Папка хранилища на сервере: {catalog.get('directory') or 'не задана'}"],
                section=section)
            return
        own = sum(1 for it in items if it.get("own"))
        title = ("Шаг 1 из 4. Выберите образ: сначала образы этого компьютера, новые сверху" if own else
                 "Шаг 1 из 4. Образов этого компьютера нет: образы других компьютеров, новые сверху")
        if catalog.get("more"):
            title += f" (показаны первые {len(items)})"
        start = 0
        while True:
            i = self.choose(title, [image_text(it) for it in items], section=section, start=start)
            if i < 0:
                return
            start = i
            if self.restore_item(items[i], section):
                return

    def restore_item(self, item: dict[str, Any], section: str) -> bool:
        """Шаги 2-4 для выбранного образа: что восстановить (диск целиком или разделы), куда, подтверждение.
        False - вернуться к списку образов."""
        parts = item["partitions"]
        whole = [d for d in item.get("disks") or [] if d.get("whole")]
        disks: list[dict[str, Any]] | None = None
        marked: set[tuple[int, int]] | list[bool] | None = None
        start = 0
        while True:
            k = len(whole)
            if whole:
                options = [whole_text(d, parts) for d in whole]
                options.append("Отдельные разделы: отметить нужные и выбрать место каждому")
                k = self.choose(f"Шаг 2 из 4. Что восстановить из образа {item['name']}?", options,
                                section=section, start=start)
                if k < 0:
                    return False
                start = k
            if disks is None:
                disks = self.local_disks()
            if k < len(whole):
                if self.restore_whole(item, whole[k], disks):
                    return True
                continue
            if len(parts) == 1:
                chosen = parts
            else:
                picked = self.pick_parts(item, parts, section, marked, preset=not whole)
                if picked is None:
                    if whole:
                        continue
                    return False
                chosen, marked = picked
            done = (self.restore_target(item, chosen[0], disks) if len(chosen) == 1
                    else self.restore_many(item, chosen, disks))
            if done:
                return True
            if len(parts) == 1 and not whole:
                return False

    def pick_parts(self, item: dict[str, Any], parts: list[dict[str, Any]], section: str, marked: Any,
                   preset: bool) -> tuple[list[dict[str, Any]], Any] | None:
        """Шаг 2: какие разделы образа восстановить. Образ с описанием дисков - дерево «диск - разделы»
        (Пробел на строке диска отмечает все его разделы), иначе список. preset - всё отмечено сразу
        (когда диска целиком на выбор нет). Ответ - разделы и отметки для повторного показа; None - Esc."""
        title = f"Шаг 2 из 4. Какие разделы восстановить из образа {item['name']}?"
        if not item.get("disks"):
            marks = marked if isinstance(marked, list) else [preset] * len(parts)
            picked = self.checklist(f"{title} Пробел - отметить или снять отметку, Enter - дальше",
                                    [image_part_text(p) for p in parts], marks, section=section,
                                    empty="Отметьте хотя бы один раздел")
            if picked is None:
                return None
            return [parts[n] for n in picked], [n in picked for n in range(len(parts))]
        meta = {d["path"]: d for d in item.get("disks") or []}
        members: dict[str, list[dict[str, Any]]] = {}
        for part in parts:
            members.setdefault(part.get("disk") or "", []).append(part)
        paths = list(members)
        groups = []
        for path in paths:
            disk = meta.get(path) or {}
            head = f"{path or 'диск неизвестен'}   {model.size_text(disk.get('size') or 0)}   " \
                   f"{disk.get('model') or ''}".rstrip()
            groups.append((head, [dict(text=image_part_text(p), enabled=True, reason="") for p in members[path]]))
        if not isinstance(marked, set):
            marked = {(g, i) for g, (_, rows) in enumerate(groups) for i in range(len(rows))} if preset else set()

        def volume(chosen: set[tuple[int, int]]) -> str:
            if not chosen:
                return "Отметьте разделы: Пробел на разделе или на строке диска (все его разделы)"
            size = sum(int(members[paths[g]][i].get("bytes") or 0) for g, i in chosen)
            return f"Отмечено разделов: {len(chosen)}, в образе {model.size_text(size)}"

        chosen = self.tree_checklist(f"{title} Пробел - отметить раздел, на строке диска - все его разделы",
                                     groups, section=section, total=volume, marked=marked)
        if chosen is None:
            return None
        return [members[paths[g]][i] for g, i in sorted(chosen)], set(chosen)

    def restore_whole(self, item: dict[str, Any], image_disk: dict[str, Any], disks: list[dict[str, Any]]) -> bool:
        """Диск образа целиком на диск этого компьютера: диск, выравнивание, план, подтверждение, запуск.
        False - вернуться к выбору разделов."""
        section = "Восстановление из образа"
        if not disks:
            self.dialog("Нет дисков", ["Диски этого компьютера не найдены."], section=section)
            return False
        size = int(image_disk.get("size") or 0)
        labels = [f"{d['path']}   {model.size_text(d.get('size') or 0)}   {d.get('model') or ''}".rstrip()
                  + ("   (меньше диска образа)" if int(d.get("size") or 0) < size else "") for d in disks]
        start = 0
        while True:
            n = self.choose(f"Шаг 3 из 4. На какой диск этого компьютера восстановить диск {image_disk['path']} образа "
                            f"({model.size_text(size)})? Все данные выбранного диска будут удалены", labels,
                            section=section, start=start)
            if n < 0:
                return False
            start = n
            target = disks[n]
            align = "keep"
            if int(target.get("size") or 0) >= size + ALIGN_MIN:
                extra = int(target.get("size") or 0) - size
                a = self.choose(f"Шаг 3 из 4. Диск {target['path']} больше диска образа на {model.size_text(extra)}. "
                                "Что сделать с лишним местом?", [text for _, text in ALIGN_CHOICES], section=section)
                if a < 0:
                    continue
                align = ALIGN_CHOICES[a][0]
            disk = dict(image=image_disk["path"], target=target["path"], align=align)
            plan = self.core(section, "Проверка диска...", "plan", image=item["image"], disk=disk)
            if not plan.get("active"):
                self.dialog("Этот диск нельзя восстановить", [plan.get("reason") or "Диск не подходит", *[
                    f"Внимание: {w}" for w in (plan.get("disk") or {}).get("warnings") or []]], section=section)
                continue
            if self.confirm_whole(item, image_disk, target, plan, disks):
                break
        rows = plan["rows"]
        shown = {p["key"]: p for p in item["partitions"]}
        self.start_job("restore", section, [dict(key=r["key"], title=f"{what_short(shown.get(r['key']) or {'path': r['key']})}"
                                                 f"  ->  {short_device(target['path'])}", total=int(r.get("total") or 0))
                                            for r in rows])
        reply = self.core(section, "Запуск восстановления...", "restore", image=item["image"], disk=disk,
                          plan_hash=plan.get("plan_hash"))
        agent.record(f"Восстановление диска {image_disk['path']} из образа {item['name']} на {target['path']}")
        self.job.update(done=reply["id"] + ":done", total=int(reply.get("total") or plan.get("total") or 0),
                        name=item["name"])
        self.job_progress()
        return True

    def confirm_whole(self, item: dict[str, Any], image_disk: dict[str, Any], target: dict[str, Any],
                      plan: dict[str, Any], disks: list[dict[str, Any]]) -> bool:
        info = plan.get("disk") or {}
        lines = [f"Что:   диск {image_disk['path']} образа целиком, {info.get('table') or image_disk.get('table')}",
                 f"Из:    образ {item['name']}, {created_text(item.get('created') or '')}, "
                 f"{item.get('host') or 'компьютер неизвестен'}",
                 f"Куда:  диск {target['path']}, {model.size_text(target.get('size') or 0)} {target.get('model') or ''}".rstrip(),
                 "", "Новая разметка:"]
        for entry in sorted(info.get("layout") or [], key=lambda e: e["start"]):
            what = entry.get("fstype") or ("без данных" if not entry.get("key") else "раздел")
            label = f" «{entry['label']}»" if entry.get("label") else ""
            lines.append(f"    {entry['number']:>2}  {model.size_text(entry['size']):>10}  {what}{label}")
        if plan.get("total"):
            lines += ["", f"Передать по сети: {model.size_text(int(plan['total']))}"]
        lines += ["", "Внимание: все разделы и данные диска " + target["path"] + " будут удалены"]
        lines += [f"Внимание: {w}" for w in info.get("warnings") or []]
        lines += ["", "Не выключайте компьютер и не отключайте сеть до конца восстановления."]
        return self.dialog("Шаг 4 из 4. Проверьте и подтвердите восстановление диска", lines, ("Отмена", "Восстановить"),
                           section="Восстановление из образа",
                           pinned=f"Будут удалены все разделы диска {target['path']}") == 1

    def pick_choice(self, what: str, choices: list[dict[str, Any]], recommended: str, section: str,
                    disks: list[dict[str, Any]], others: dict[str, str] | None = None) -> dict[str, Any] | None:
        """Куда восстановить раздел: варианты плана со схемой диска, недоступные - с причиной; None - Esc."""
        labels = []
        for c in choices:
            text = choice_label(c, disks)
            if not c["enabled"]:
                text += f"   (недоступно: {c['reason'] or 'нет'})"
            elif c["value"] == recommended:
                text += "   - рекомендуется"
            labels.append(text)
        start = next((n for n, c in enumerate(choices) if c["value"] == recommended and c["enabled"]),
                     next(n for n, c in enumerate(choices) if c["enabled"]))
        while True:
            k = self.choose(f"Шаг 3 из 4. Куда восстановить {what}?", labels, section=section, start=start,
                            preview=lambda n, row, width: self.map_preview(choices[n]["value"], disks,
                                                                           others)(row, width),
                            preview_rows=3)
            if k < 0:
                return None
            start = k
            if choices[k]["enabled"]:
                return choices[k]
            self.dialog("Этот вариант недоступен", [choices[k]["reason"] or "Выберите другой вариант"], section=section)

    def restore_target(self, item: dict[str, Any], part: dict[str, Any], disks: list[dict[str, Any]]) -> bool:
        """Место назначения, подтверждение и запуск; False - вернуться к выбору образа."""
        section = "Восстановление из образа"
        what = image_part_text(part)
        plan = self.core(section, "Проверка дисков этого компьютера...", "plan", image=item["image"], key=part["key"])
        choices = plan.get("choices") or []
        if not any(c["enabled"] for c in choices):
            reasons = [f"{c['text']}: {c['reason']}" for c in choices if c.get("reason")]
            self.dialog("Этот раздел некуда восстановить на этом компьютере",
                        [plan.get("reason") or "Подходящего раздела или свободного места нет.", *reasons,
                         "Освободите место в «Диски и разделы» или выберите другой раздел образа."], section=section)
            return False
        choice = self.pick_choice(what, choices, plan.get("choice") or "", section, disks)
        if choice is None:
            return False
        if choice["value"] != plan.get("choice") or not plan.get("active"):
            plan = self.core(section, "Проверка выбранного места...", "plan",
                             image=item["image"], key=part["key"], choice=choice["value"])
            if plan.get("choice") != choice["value"] or not plan.get("active"):
                raise ValueError(plan.get("reason") or "Выбранный вариант недоступен")
        total = int(plan.get("total") or 0)
        where = choice_label(choice, disks)
        lines = [f"Что:   {what}",
                 f"Из:    образ {item['name']}, {created_text(item.get('created') or '')}, "
                 f"{item.get('host') or 'компьютер неизвестен'}",
                 f"Куда:  {' '.join(where.split())}"]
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
        if self.dialog("Шаг 4 из 4. Проверьте и подтвердите восстановление", lines, ("Отмена", "Восстановить"),
                       section=section, pinned=restore_summary([choice["value"]]),
                       preview=self.confirm_map([choice["value"]], disks)) != 1:
            return False
        target = target_text(dict(choice=choice["value"], choices=choices), disks)
        self.start_job("restore", section, [dict(key=part["key"], title=f"{what_short(part)}  ->  {target}",
                                                 total=total)])
        reply = self.core(section, "Запуск восстановления...", "restore", image=item["image"],
                          key=part["key"], choice=choice["value"], plan_hash=plan.get("plan_hash"))
        agent.record(f"Восстановление из образа {item['name']}: {what} -> {choice['text']}")
        self.job.update(done=reply["id"] + ":done", total=int(reply.get("total") or total), name=item["name"])
        self.job_progress()
        return True

    def restore_many(self, item: dict[str, Any], parts: list[dict[str, Any]], disks: list[dict[str, Any]]) -> bool:
        """Несколько разделов образа: план (место каждого раздела, Enter на строке - выбрать другое),
        подтверждение и запуск одним переносом; False - вернуться к отметкам разделов."""
        section = "Восстановление из образа"
        keys = [p["key"] for p in parts]
        names = {p["key"]: image_part_text(p) for p in parts}
        brief = {p["key"]: what_short(p) for p in parts}
        pins: dict[str, str] = {}
        start = len(keys)
        while True:
            plan = self.core(section, "Проверка дисков этого компьютера...", "plan",
                             image=item["image"], keys=keys, choices=dict(pins))
            rows = plan.get("rows")
            if not isinstance(rows, list) or [r.get("key") for r in rows] != keys:
                raise ValueError("Программа на сервере восстанавливает только один раздел за раз: "
                                 "обновите её или отметьте один раздел")
            width = max(len(brief[k]) for k in keys)
            labels = []
            for row in rows:
                target = target_text(row, disks)
                if not row["active"]:
                    target = "место не выбрано" + (f" ({row['reason']})" if row.get("reason") else "")
                labels.append(f"{brief[row['key']]:<{width}}  ->  {target}")
            labels.append("Восстановить")
            numbers = {r["choice"]: str(n) for n, r in enumerate(rows, 1) if r["active"]}

            def preview(n: int, top: int, cells: int, rows_: list = rows, numbers_: dict = numbers) -> None:
                if n < len(rows_) and rows_[n]["active"]:
                    self.map_preview(rows_[n]["choice"], disks, numbers_)(top, cells)

            k = self.choose("Шаг 3 из 4. Что куда пойдёт. Enter на разделе - выбрать другое место", labels,
                            section=section, start=start, preview=preview, preview_rows=3)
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
                choice = self.pick_choice(names[row["key"]], row["choices"], row["choice"], section, disks, numbers)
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
                checked = self.core(section, "Проверка выбранных мест...", "plan",
                                    image=item["image"], keys=keys, choices=dict(pins))
                if {r["key"]: r["choice"] for r in checked.get("rows") or []} != choices or not checked.get("active"):
                    self.dialog("План изменился", [checked.get("reason") or "Проверьте места разделов ещё раз."],
                                section=section)
                    continue
                plan, rows = checked, checked["rows"]
            if self.confirm_many(item, rows, names, int(plan.get("total") or 0), disks):
                break
        self.start_job("restore", section, [dict(key=r["key"], title=f"{brief[r['key']]}  ->  {target_text(r, disks)}",
                                                 total=int(r.get("total") or 0)) for r in rows])
        reply = self.core(section, "Запуск восстановления...", "restore", image=item["image"], keys=keys,
                          choices=choices, plan_hash=plan.get("plan_hash"))
        targets = [next((c["text"] for c in r["choices"] if c["value"] == r["choice"]), r["choice"]) for r in rows]
        what = plural(len(keys), "раздел", "раздела", "разделов")
        agent.record(f"Восстановление из образа {item['name']}: {what} -> {'; '.join(targets)}")
        self.job.update(done=reply["id"] + ":done", total=int(reply.get("total") or plan.get("total") or 0),
                        name=item["name"])
        self.job_progress()
        return True

    def confirm_many(self, item: dict[str, Any], rows: list[dict[str, Any]], names: dict[str, str], total: int,
                     disks: list[dict[str, Any]]) -> bool:
        section = "Восстановление из образа"
        lines = [f"Из: образ {item['name']}, {created_text(item.get('created') or '')}, "
                 f"{item.get('host') or 'компьютер неизвестен'}", ""]
        effects = []
        for number, row in enumerate(rows, 1):
            choice = next((c for c in row["choices"] if c["value"] == row["choice"]), {"value": row["choice"]})
            lines.append(f"[{number}] {names[row['key']]}")
            lines.append(f"    куда: {' '.join(choice_label(choice, disks).split())}; {uuid_text(row)}")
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
        choices = [r["choice"] for r in rows]
        return self.dialog("Шаг 4 из 4. Проверьте и подтвердите восстановление", lines, ("Отмена", "Восстановить"),
                           section=section, pinned=restore_summary(choices), preview=self.confirm_map(choices, disks)) == 1

    # ------------------------------------------------------------------ ход

    def start_job(self, kind: str, section: str, items: list[dict[str, Any]]) -> None:
        """Ход новой операции с образом; сбрасывается до запроса, чтобы не потерять первые этапы."""
        agent.operation.update(stage="", key="", finished=[])
        agent.transfer.update(done=0, active=False, part_done=0, part_total=0)
        self.job = dict(kind=kind, section=section, items=items, started=time.monotonic(), sending=0.0, done="",
                        name="", total=0)

    def job_state(self) -> tuple[int, list[str], int]:
        """Этап (номер в списке этапов), состояния разделов и переданный объём."""
        job = self.job
        saving = job["kind"] == "save"
        finished = agent.operation["finished"]
        current = agent.operation["key"] if agent.transfer["active"] else ""
        states, done = [], 0
        for item in job["items"]:
            if item["key"] in finished:
                states.append("готово")
                done += item["total"]
            elif item["key"] == current:
                if saving:
                    part, whole = agent.transfer["part_done"], agent.transfer["part_total"]
                    share = part / whole if whole else 0.0
                else:
                    share = agent.transfer["done"] / item["total"] if item["total"] else 0.0
                share = min(1.0, share)
                states.append(f"{int(share * 100):3}%")
                done += int(item["total"] * share)
            else:
                states.append("ожидает")
        order = ("check", "transfer", "finalize") if saving else ("check", "prepare", "transfer", "finalize")
        name = agent.operation["stage"] or "check"
        stage = order.index(name) if name in order else 0
        if all(s == "готово" for s in states):
            stage = len(order) - 1
        return stage, states, done

    def job_progress(self) -> None:
        """Этапы, разделы и объём операции с образом до итога; Esc возвращает в меню, операция продолжается."""
        job = self.job
        if job is None or not job["done"]:
            return
        saving = job["kind"] == "save"
        stages = (("Проверка", "Передача", "Завершение") if saving
                  else ("Проверка", "Подготовка", "Передача", "Завершение"))
        total = sum(i["total"] for i in job["items"]) or job["total"]
        self.screen.timeout(1000)
        while True:
            with agent.answered:
                result = agent.replies.pop(job["done"], None)
            if result is not None:
                break
            stage, states, done = self.job_state()
            if agent.transfer["active"]:
                job["sending"] = job["sending"] or time.monotonic()
            self.header(job["section"])
            self.put(2, 2, job["name"], self.accent)
            x = 2
            for n, name in enumerate(stages):
                label = f"[{'+' if n < stage else '>' if n == stage else ' '}] {name}"
                self.put(3, x, label, self.good if n < stage else self.title if n == stage else 0)
                x += len(label) + 3
            rows = max(1, self.h - 15)
            shown = next((n for n, s in enumerate(states) if s.endswith("%")), 0)
            first = min(max(0, shown - rows + 1), max(0, len(states) - rows))
            y = 5
            for item, state in list(zip(job["items"], states))[first:first + rows]:
                style = self.good if state == "готово" else self.bright if state.endswith("%") else 0
                self.put(y, 2, f"{state:>8}   {item['title']}", style)
                y += 1
            percent = min(100, done * 100 // total) if total else 0
            width = max(10, self.w - 12)
            filled = width * percent // 100
            y += 1
            self.put(y, 2, "[" + "#" * filled + "." * (width - filled) + f"] {percent:3}%", self.good)
            line = f"{'Передано' if saving else 'Принято'} {model.size_text(done)} из {model.size_text(total)}"
            if job["sending"] and done:
                rate = done / max(1.0, time.monotonic() - job["sending"])
                line += f"   {model.size_text(int(rate))}/с"
                if total > done:
                    line += f"   осталось около {duration_text((total - done) / rate)}"
            self.put(y + 1, 2, line)
            self.put(y + 2, 2, f"Прошло {duration_text(time.monotonic() - job['started'])}")
            if not agent.connected.is_set():
                self.put(y + 3, 2, "Нет связи с сервером. Проверьте сеть.", self.warn)
            elif not job["sending"]:
                self.put(y + 3, 2, "Ожидание начала передачи...")
            self.put(y + 4, 2, "Не выключайте питание.", self.warn)
            self.put(self.h - 1, 0, "  Esc  В меню (операция продолжится, вернуться - «Образы и копирование»)"
                     .ljust(self.w), self.bar)
            self.screen.refresh()
            if self.screen.getch() in BACK_KEYS:
                return
        self.job = None
        notes = [f"Внимание: {w}" for w in result.get("warnings") or []]
        took = duration_text(time.monotonic() - job["started"])
        action = "Сохранение в образ" if saving else "Восстановление из образа"
        section = job["section"]
        if not result.get("ok"):
            error = result.get("error") or "Ошибка"
            agent.record(f"{action} {job['name']}: {error}")
            self.dialog("Ошибка сохранения" if saving else "Ошибка восстановления",
                        [error, *notes, "", "Подробности - в журнале (F4)."], section=section)
            return
        agent.record(f"{action} {job['name']} завершено за {took}")
        if saving:
            size = f", {model.size_text(result['bytes'])}" if result.get("bytes") else ""
            self.dialog("Образ сохранён", [f"Образ {job['name']}{size} записан на сервер за {took}.",
                                           *[i["title"] for i in job["items"]], *notes], section=section)
            return
        done_text = "Разделы восстановлены" if len(job["items"]) > 1 else "Раздел восстановлен"
        answer = self.dialog("Восстановление завершено", [
            f"{done_text} из образа {job['name']} за {took}.", *[i["title"] for i in job["items"]], *notes,
            "", "Чтобы загрузить систему, перезагрузите компьютер."],
            ("В меню", "Перезагрузить компьютер"), section=section)
        if answer == 1:
            self.reboot()
