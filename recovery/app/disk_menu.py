"""Разметка, копирование и выбор ISO."""

from __future__ import annotations

import io
import os
import secrets
import time
from pathlib import Path, PurePosixPath
from typing import Any, BinaryIO

import agent
from console import Back, Console
import remote_clone as host
from core.hosts.partitions import model


# Файловые системы, которые консоль создаёт и форматирует.
FILESYSTEMS = ("ext4", "xfs", "btrfs", "vfat", "swap")
# Разделы, на которых консоль ищет файл ISO: их должен читать и initramfs установщика МОС.
ISO_FILE_FS = ("vfat", "ext2", "ext3", "ext4", "xfs", "btrfs")
BROWSE_ROOT = Path("/run/dno-browse")
EXPORT_ROOT = Path("/run/dno-export")


def usb_target(node: dict[str, Any]) -> bool:
    """Запись только на отдельный раздел USB, вне системного ESP."""
    if node.get("type") != "part" or node.get("ro") or node.get("fstype") not in ("vfat", "exfat", "ext4"):
        return False
    if node.get("parttype", "").lower() in ("c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "0xef"):
        return False
    path = (Path("/sys/class/block") / Path(node["path"]).name).resolve()
    return any(s.startswith("usb") and s[3:].isdigit() for s in path.parts)


def copy_new(source: BinaryIO, target: Path, size: int) -> None:
    """Не перезаписываем существующие файлы даже при совпадении имён без учёта регистра."""
    with target.open("xb") as output:
        try:
            written = 0
            while chunk := source.read(1024 * 1024):
                written += output.write(chunk)
            if written != size:
                raise OSError("Не удалось прочитать файл полностью")
            output.flush()
            os.fsync(output.fileno())
        except OSError:
            target.unlink(missing_ok=True)
            raise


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

        def preview(index: int, row: int, width: int) -> None:
            marks = {parts[index]["start"]: ">>"} if index < len(parts) else {}
            self.disk_map(row, width, disk, marks)

        j = self.choose(disk["path"], options + ["Создать раздел", "Новая таблица GPT (удалит разделы)"],
                        preview=preview, preview_rows=2)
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
        agent.record(f"Консоль: изменение разметки {disk['path']}")
        reply = host.part_apply(dict(op=secrets.token_hex(8), steps=plan["steps"]))
        notes = list((reply or {}).get("notes") or [])
        if op["op"] == "check" and not notes:
            notes.append(f"Проверка {op['part']}: ошибок не найдено")
        for note in notes:
            agent.record(note)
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
        agent.record(f"Консоль: поблочная копия {src['path']} в {dst['path']}")
        started = time.monotonic()
        last = 0.0

        def progress(done: int, total: int) -> None:
            nonlocal last
            now = time.monotonic()
            if now - last < 0.5 and done < total:
                return
            last = now
            percent = min(100, done * 100 // max(total, 1))
            width = self.w - 12
            count = width * percent // 100
            speed = int(done / max(0.1, now - started))
            self.header("Копирование раздела")
            self.put(2, 2, f"{src['path']}  ->  {dst['path']}", self.bright)
            self.put(4, 2, "[" + "#" * count + "." * (width-count) + f"] {percent:3}%", self.good)
            self.put(6, 2, f"{model.size_text(done)} из {model.size_text(total)}   {model.size_text(speed)}/с")
            self.line(8, "Не выключайте питание." if done < total else "Завершение записи. Не выключайте питание.")
            self.screen.refresh()

        with open(src["path"], "rb", buffering=0) as source:
            reply = host.receive_image(dict(op=secrets.token_hex(8), device=dst["path"], size=src["size"],
                                            keep_uuid=dst["uuid"] if src["fstype"] == dst["fstype"] else ""),
                                       source.fileno(), progress=progress)
        notes = list(reply.get("warnings", []))
        if src["uuid"] and host.blkid(dst["path"]).get("uuid") == src["uuid"]:
            notes.append("UUID совпадают. Отключите копию перед загрузкой ОС.")
        agent.record(f"Поблочная копия {src['path']} в {dst['path']} завершена")
        for note in notes:
            agent.record(note)
        self.dialog("Копирование завершено", notes or ["Готово"])

    def filesystem(self) -> str:
        i = self.choose("Файловая система", list(FILESYSTEMS))
        if i < 0:
            raise Back
        return FILESYSTEMS[i]

    # ------------------------------------------------------------------ выбор из списков

    def export_usb(self, source: BinaryIO, filename: str, size: int, parent: str = "") -> None:
        """Получатель выбирается явно и проверяется повторно перед подключением."""
        boot = (self.profile.get("esp") or {}).get("device")
        targets = [n for n in host.lsblk_nodes() if usb_target(n) and n["parent"] != parent
                   and n["path"] != boot and not host.device_busy(n["path"])]
        if not targets:
            raise ValueError("Подключите USB-накопитель со свободным для подключения разделом FAT, exFAT или ext4")
        k = self.choose("На какой раздел USB скопировать файл?", [part_text(n) for n in targets])
        if k < 0:
            return
        node = targets[k]
        device = node["path"]
        if self.dialog("Скопировать файл на USB?", [f"Файл: {filename}", f"Размер: {model.size_text(size)}",
                       f"Куда: {device}, в корневую папку", "Существующие файлы не заменяются."],
                       ("Отмена", "Скопировать")) != 1:
            return
        if (not filename or Path(filename).name != filename or filename in (".", "..")
                or node not in host.lsblk_nodes() or not usb_target(node) or host.device_busy(device)):
            raise ValueError("USB-накопитель изменился или занят")
        self.header("Копирование на USB")
        self.line(3, "Идёт запись. Не извлекайте накопитель.")
        self.screen.refresh()
        EXPORT_ROOT.mkdir(exist_ok=True)
        host.run(["mount", "-t", node["fstype"], "-o", "rw,nosuid,nodev,noexec", device, str(EXPORT_ROOT)])
        try:
            try:
                copy_new(source, EXPORT_ROOT / filename, size)
            except FileExistsError:
                raise ValueError("Файл с таким именем уже есть на USB. Он остался без изменений.") from None
        finally:
            host.run(["umount", str(EXPORT_ROOT)])
        agent.record(f"Файл {filename} ({model.size_text(size)}) записан на USB {device}")
        self.dialog("Файл записан", [f"{device}:/{filename}", model.size_text(size)])

    def export_report(self, lines: list[str]) -> None:
        """Передаём только показанную сводку без профиля и ключей."""
        data = ("\n".join(lines) + "\n").encode("utf-8")
        self.export_usb(io.BytesIO(data), time.strftime("recovery-%Y%m%d-%H%M%S.txt"), len(data))

    def rescue_file(self) -> None:
        nodes = [n for n in host.lsblk_nodes() if n["type"] == "part" and
                 n["fstype"] in (*ISO_FILE_FS, "exfat", "ntfs", "xfs") and not host.device_busy(n["path"])]
        k = self.choose("Выберите раздел для чтения", [part_text(n) for n in nodes])
        if k >= 0:
            self.browse(nodes[k]["path"], "", nodes[k])

    def browse(self, device: str, suffix: str, export: dict[str, Any] | None = None) -> str:
        """Папки раздела (только чтение) и файлы с расширением suffix. Esc - на уровень выше."""
        BROWSE_ROOT.mkdir(exist_ok=True)
        fs = (export or {}).get("fstype", "")
        options_ro = {"btrfs": "ro,nologreplay", "ntfs": "ro,norecover"}.get(fs, host.ro_mount_options(fs))
        driver = ["-t", "ntfs3"] if fs == "ntfs" else []
        host.run(["mount", *driver, "-o", options_ro + ",nosuid,nodev,noexec", device, str(BROWSE_ROOT)])
        try:
            rel = PurePosixPath()
            while True:
                try:
                    entries = sorted(os.scandir(BROWSE_ROOT / rel), key=lambda e: e.name.lower())
                except OSError as error:
                    raise ValueError(f"Папка не читается: {error}") from error
                dirs = [e.name for e in entries if (export or not e.name.startswith(".")) and e.is_dir(follow_symlinks=False)]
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
                entry = files[i - len(dirs)]
                if export:
                    with open(entry.path, "rb") as source:
                        self.export_usb(source, entry.name, os.fstat(source.fileno()).st_size, export["parent"])
                    continue
                return (rel / entry.name).as_posix()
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
