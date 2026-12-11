"""Разметка, копирование и выбор ISO."""

from __future__ import annotations

import os
import secrets
from pathlib import Path, PurePosixPath
from typing import Any

from console import Back, Console
import remote_clone as host
from core.hosts.partitions import model


# Файловые системы, которые консоль создаёт и форматирует.
FILESYSTEMS = ("ext4", "xfs", "btrfs", "vfat", "swap")
# Разделы, на которых консоль ищет файл ISO: их должен читать и initramfs установщика МОС.
ISO_FILE_FS = ("vfat", "ext2", "ext3", "ext4", "xfs", "btrfs")
BROWSE_ROOT = Path("/run/dno-browse")


def part_text(part: dict[str, Any]) -> str:
    bits = [part.get("path") or "", part.get("fstype") or "без ФС"]
    if part.get("label"):
        bits.append(f"«{part['label']}»")
    if part.get("mount"):
        bits.append(part["mount"])
    bits.append(model.size_text(part.get("size") or 0))
    return "  ".join(bits)


class DiskMenu(Console):
    def ask_mib(self, title: str, initial: int, limit: int, low: int = model.MIB) -> int:
        """Размер в МиБ от low до limit байт; неверный ввод - повтор с пояснением."""
        least = max(1, -(-low // model.MIB))
        most = max(least, limit // model.MIB)
        value, error = str(min(most, max(least, initial // model.MIB))), ""
        while True:
            value = self.ask(f"{title}, МиБ (от {least} до {most})", error=error, initial=value)
            if value.isdecimal() and least <= int(value) <= most:
                return int(value) * model.MIB
            error = f"Введите целое число МиБ от {least} до {most}"

    def disks(self) -> None:
        data = host.inspect()
        disks = data["disks"]
        i = self.choose("Диски", [f"{d['path']}   {model.size_text(d['size'])}   {d.get('table') or 'без таблицы'}   "
                                  f"{d.get('model') or ''}" for d in disks])
        if i < 0:
            return
        disk = disks[i]
        parts = disk["partitions"]
        options = [part_text(p) for p in parts]
        j = self.choose(disk["path"], options + ["Создать раздел", "Новая таблица GPT (удалит разделы)"])
        if j < 0:
            return
        op: dict[str, Any]
        if j == len(parts) + 1:
            op = dict(op="table", disk=disk["path"], label="gpt")
        elif j == len(parts):
            spaces = disk["free"]
            if not spaces:
                raise ValueError(f"На {disk['path']} нет свободного места")
            n = 0 if len(spaces) == 1 else self.choose(
                "Свободное место", [f"{model.size_text(x['size'])} от {x['start']}" for x in spaces])
            if n < 0:
                return
            size = self.ask_mib("Размер нового раздела", spaces[n]["size"], spaces[n]["size"])
            op = dict(op="create", disk=disk["path"], id="a", start=spaces[n]["start"], size=size,
                      fstype=self.filesystem())
        else:
            part = parts[j]
            n = self.choose(part_text(part), ["Проверить ФС", "Метка", "Изменить размер", "Форматировать", "Удалить"])
            if n < 0:
                return
            op = dict(op=["check", "label", "resize", "format", "delete"][n], part=part["path"])
            if n == 1:
                op["label"] = self.ask("Метка", initial=part.get("label") or "")
            if n == 2:
                layout = model.Layout(data)
                place = layout.disk(disk["path"])
                found = next(x for x in place["partitions"] if x["path"] == part["path"])
                reason, bounds = layout.resize_info(place, found)
                if reason:
                    raise ValueError(reason)
                high = bounds["max_end"] - part["start"] if bounds["grow"] else part["size"]
                low = bounds["min_size"] if bounds["shrink"] else part["size"]
                if low >= high:
                    raise ValueError("Размер этого раздела изменить нельзя: нет места или программ для ФС")
                op.update(start=part["start"], size=self.ask_mib("Новый размер", part["size"], high, low))
            if n == 3:
                op["fstype"] = self.filesystem()
        plan = model.simulate(data, [op])
        if not plan["ok"]:
            raise ValueError(plan["operations"][0]["error"])
        steps = [s.get("text") or "" for s in plan["steps"]]
        if self.dialog("Применить к " + disk["path"] + "?", steps + ["", "Внимание: изменения разметки сразу "
                       "записываются на диск, отменить их нельзя."], ("Отмена", "Применить")) != 1:
            return
        if model.fingerprint(host.inspect()) != model.fingerprint(data):
            raise ValueError("Разметка изменилась с момента чтения: откройте диск заново")
        self.header("Диски и разделы")
        self.line(2, "Применение изменений. Не выключайте питание.")
        self.screen.refresh()
        reply = host.part_apply(dict(op=secrets.token_hex(8), steps=plan["steps"]))
        notes = list((reply or {}).get("notes") or [])
        if op["op"] == "check" and not notes:
            notes.append(f"Проверка {op['part']}: ошибок не найдено")
        self.dialog("Проверка завершена" if op["op"] == "check" else "Изменения применены", [*steps, *notes])

    # ------------------------------------------------------------------ загрузка UEFI

    def clone(self) -> None:
        """Поблочная копия между свободными разделами разных дисков."""
        parts = [n for n in host.lsblk_nodes() if n["type"] == "part" and not host.device_busy(n["path"])]
        labels = [f"{n['path']} {model.size_text(n['size'])} {n['fstype']} {n['label']}" for n in parts]
        i = self.choose("Источник", labels)
        if i < 0:
            return
        src = parts[i]
        targets = [k for k, n in enumerate(parts) if n["parent"] != src["parent"]
                   and n["size"] == src["size"] and not n.get("ro")]
        if not targets:
            raise ValueError("Нужен свободный раздел такого же размера на другом диске")
        j = self.choose("Назначение", [labels[k] for k in targets])
        if j < 0:
            return
        dst = parts[targets[j]]
        if self.dialog(f"Копировать {src['path']} в {dst['path']}?",
                       [f"Источник: {labels[i]}", f"Назначение: {labels[targets[j]]}",
                        "Внимание: все данные раздела назначения будут потеряны."],
                       ("Отмена", "Заменить раздел поблочно")) != 1:
            return
        for n in (src, dst):
            if n not in host.lsblk_nodes() or host.device_busy(n["path"]):
                raise ValueError("Устройство изменилось или занято")
        self.screen.erase()
        self.line(1, "Копирование. Не выключайте питание.")
        self.screen.refresh()
        with open(src["path"], "rb", buffering=0) as source:
            reply = host.receive_image(dict(op=secrets.token_hex(8), device=dst["path"], size=src["size"],
                                            keep_uuid=dst["uuid"] if src["fstype"] == dst["fstype"] else ""),
                                       source.fileno())
        notes = list(reply.get("warnings", []))
        if src["uuid"] and host.blkid(dst["path"]).get("uuid") == src["uuid"]:
            notes.append("UUID совпадают. Отключите копию перед загрузкой ОС.")
        self.dialog("Копирование завершено", notes or ["Готово"])

    def filesystem(self) -> str:
        i = self.choose("Файловая система", list(FILESYSTEMS))
        if i < 0:
            raise Back
        return FILESYSTEMS[i]

    # ------------------------------------------------------------------ выбор из списков

    def browse(self, device: str, suffix: str) -> str:
        """Папки раздела (только чтение) и файлы с расширением suffix. Esc - на уровень выше."""
        BROWSE_ROOT.mkdir(exist_ok=True)
        host.run(["mount", "-o", "ro,nosuid,nodev,noexec", device, str(BROWSE_ROOT)])
        try:
            rel = PurePosixPath()
            while True:
                try:
                    entries = sorted(os.scandir(BROWSE_ROOT / rel), key=lambda e: e.name.lower())
                except OSError as error:
                    raise ValueError(f"Папка не читается: {error}") from error
                dirs = [e.name for e in entries if not e.name.startswith(".") and e.is_dir(follow_symlinks=False)]
                files = [e for e in entries if e.name.lower().endswith(suffix) and e.is_file(follow_symlinks=False)]
                up = [".. (на уровень выше)"] if rel.parts else []
                options = up + [name + "/" for name in dirs] + [
                    f"{e.name}   {model.size_text(e.stat().st_size)}" for e in files]
                title = f"{device}:/{rel.as_posix() if rel.parts else ''}   папки и файлы {suffix}"
                i = self.choose(title, options)
                if i < 0 or (up and i == 0):
                    if not rel.parts:
                        raise Back
                    rel = rel.parent
                    continue
                i -= len(up)
                if i < len(dirs):
                    rel = rel / dirs[i]
                    continue
                return (rel / files[i - len(dirs)].name).as_posix()
        finally:
            host.run(["umount", str(BROWSE_ROOT)], check=False)

    def iso_source(self) -> tuple[str, str]:
        """Носитель ISO 9660 (DVD, USB с записанным образом) или файл ISO на разделе."""
        nodes = host.lsblk_nodes()
        media = [n for n in nodes if n.get("fstype") == "iso9660"]
        parts = [n for n in nodes if n.get("type") == "part" and n.get("fstype") in ISO_FILE_FS
                 and not host.device_busy(n["path"])]
        options = [f"{n['path']}   {n.get('label') or 'ISO 9660'}   {model.size_text(n['size'])}" for n in media]
        options += [f"Файл ISO на {n['path']}   {n['fstype']}   {n.get('label') or ''}   {model.size_text(n['size'])}"
                    for n in parts]
        if not options:
            raise ValueError("Нет носителя ISO 9660 и разделов, где может лежать файл ISO")
        i = self.choose("Откуда запустить установщик МОС", options)
        if i < 0:
            raise Back
        if i < len(media):
            return media[i]["path"], ""
        device = parts[i - len(media)]["path"]
        return device, self.browse(device, ".iso")

    # ------------------------------------------------------------------ хранилище образов dno-tool
