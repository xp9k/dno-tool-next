"""Образ ISO с установщиком Anaconda: файловая система ISO 9660 (основной описатель, Joliet, имена
Rock Ridge), пункт установки из настроек загрузчика образа и параметры ядра установщика.

Образ читается на компьютере ядра от имени пользователя программы (session_user.as_user): нужен
только каталог и маленькие файлы (настройки загрузчика), размеры ядра и initrd. Сам образ на хост
пишется потоком целиком (команда install-write), загрузчик хоста получает одноразовый пункт с ядром
и initrd образа (install-boot), а корень установщика - раздел с образом по UUID ISO 9660.
"""

from __future__ import annotations

import re
import shlex
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, BinaryIO

from core import session_user

SECTOR = 2048
# Настройки загрузчика образа, которые читаются (первый найденный файл с пунктом установки).
GRUB_CONFIGS = ("EFI/BOOT/grub.cfg", "boot/grub2/grub.cfg", "boot/grub/grub.cfg", "EFI/BOOT/BOOT.conf")
ISOLINUX_CONFIGS = ("isolinux/isolinux.cfg", "syslinux/syslinux.cfg", "isolinux.cfg")
CONFIG_MAX = 1024 * 1024
DIR_MAX = 4 * 1024 * 1024
# Параметры, которые окно задаёт само: прежние значения из пункта образа отбрасываются.
DROP_KEYS = ("inst.lang", "locale.LANG", "locale.LANGUAGE", "inst.vnc", "inst.vncpassword", "inst.vncconnect",
             "ip", "ifname", "BOOTIF", "rd.neednet", "inst.text", "inst.cmdline", "rd.live.check", "inst.graphical",
             "inst.sshd", "rd.live.ram", "inst.ks", "systemd.unit")
# quiet убирается: экран хоста показывает ход загрузки (поиск раздела образа, копирование в память, сеть),
# иначе зависание до запуска установщика выглядит чёрным экраном.
DROP_WORDS = ("quiet", "rhgb", "splash", "splash=silent", "logo.nologo", "nomodeset", "noapic", "acpi=off")
LANGS = ("ru_RU", "en_US")
# Метка в параметрах: скрипт хоста заменяет её UUID записанного раздела (blkid).
UUID_MARK = "@ISO_UUID@"
# Корень живого образа, который dracut копирует в память при rd.live.ram=1.
LIVE_IMAGES = ("LiveOS/squashfs.img", "LiveOS/rootfs.img")
ARG_RE = re.compile(r"^[A-Za-z0-9._:=,/@+-]+$")


class IsoError(Exception):
    """Образ не читается или на нём нет установщика."""


@dataclass
class IsoEntry:
    name: str
    lba: int
    size: int
    is_dir: bool


@dataclass
class Installer:
    title: str
    config: str
    kernel: str
    initrd: list[str]
    args: str
    kernel_size: int = 0
    initrd_size: int = 0

    def as_dict(self) -> dict[str, Any]:
        return {"title": self.title, "config": self.config, "kernel": self.kernel, "initrd": list(self.initrd),
                "args": self.args, "kernel_size": self.kernel_size, "initrd_size": self.initrd_size}


@dataclass
class IsoInfo:
    path: str
    name: str
    size: int
    label: str
    uuid: str
    installer: Installer | None = None
    error: str = ""
    entries: list[str] = field(default_factory=list)
    # Живой образ (root=live:): размер корня установщика, который rd.live.ram=1 копирует в память;
    # 0 - образ не живой, загрузка в память невозможна.
    live_size: int = 0

    def as_dict(self) -> dict[str, Any]:
        return {"path": self.path, "name": self.name, "size": self.size, "label": self.label, "uuid": self.uuid,
                "installer": self.installer.as_dict() if self.installer else None, "error": self.error,
                "entries": list(self.entries), "live_size": self.live_size}


# --------------------------------------------------------------------------- ISO 9660


def _date_uuid(raw: bytes) -> str:
    """UUID ISO 9660, как его показывают blkid и GRUB: дата описателя "ГГГГ-ММ-ДД-чч-мм-сс-сс"."""
    digits = raw[:16].decode("ascii", "replace")
    if not digits.isdigit() or digits == "0" * 16:
        return ""
    return "-".join((digits[0:4], digits[4:6], digits[6:8], digits[8:10], digits[10:12], digits[12:14],
                     digits[14:16]))


class IsoReader:
    """Чтение каталогов и файлов ISO 9660 из открытого файла (Joliet, если он есть, иначе основной
    описатель с именами Rock Ridge)."""

    def __init__(self, handle: BinaryIO) -> None:
        self.handle = handle
        self.label = ""
        self.uuid = ""
        self.block = SECTOR
        self.root: tuple[int, int] | None = None
        self.joliet = False
        primary = None
        joliet = None
        for index in range(16, 64):
            data = self._read(index * SECTOR, SECTOR)
            if len(data) < SECTOR or data[1:6] != b"CD001":
                break
            kind = data[0]
            if kind == 255:
                break
            if kind == 1 and primary is None:
                primary = data
            elif kind == 2 and data[88:91] in (b"%/@", b"%/C", b"%/E"):
                joliet = data
        if primary is None:
            raise IsoError("Это не образ ISO 9660")
        self.label = primary[40:72].decode("ascii", "replace").strip()
        self.block = struct.unpack_from("<H", primary, 128)[0] or SECTOR
        # Как у blkid: дата изменения, без неё - дата создания.
        self.uuid = _date_uuid(primary[830:847]) or _date_uuid(primary[813:830])
        source = joliet or primary
        self.joliet = joliet is not None
        record = source[156:190]
        self.root = (struct.unpack_from("<I", record, 2)[0], struct.unpack_from("<I", record, 10)[0])

    def _read(self, offset: int, size: int) -> bytes:
        self.handle.seek(offset)
        return self.handle.read(size)

    def _name(self, record: bytes) -> str:
        length = record[32]
        raw = record[33:33 + length]
        if raw in (b"\x00", b"\x01"):
            return "." if raw == b"\x00" else ".."
        if self.joliet:
            name = raw.decode("utf-16-be", "replace")
        else:
            name = raw.decode("ascii", "replace")
            # Имя Rock Ridge (NM) - в области системного использования после имени.
            area = record[33 + length + (0 if length % 2 else 1):record[0]]
            rr = self._rock_name(area)
            if rr:
                return rr
        name = name.split(";", 1)[0]
        if name.endswith(".") and not self.joliet:
            name = name[:-1]
        return name

    @staticmethod
    def _rock_name(area: bytes) -> str:
        parts = []
        pos = 0
        while pos + 4 <= len(area):
            tag, size = area[pos:pos + 2], area[pos + 2]
            if size < 4 or pos + size > len(area):
                break
            if tag == b"NM":
                parts.append(area[pos + 5:pos + size].decode("utf-8", "replace"))
            pos += size
        return "".join(parts)

    def listdir(self, lba: int, size: int) -> list[IsoEntry]:
        data = self._read(lba * self.block, min(size, DIR_MAX))
        entries = []
        pos = 0
        while pos < len(data):
            length = data[pos]
            if length == 0:
                # Записи не пересекают границу сектора: остаток сектора пуст.
                pos = (pos // SECTOR + 1) * SECTOR
                continue
            record = data[pos:pos + length]
            pos += length
            if len(record) < 34:
                break
            name = self._name(record)
            if name in (".", ".."):
                continue
            flags = record[25]
            entry = IsoEntry(name, struct.unpack_from("<I", record, 2)[0], struct.unpack_from("<I", record, 10)[0],
                             bool(flags & 2))
            # Файл из нескольких частей (больше 4 ГиБ): размеры частей складываются.
            same = next((e for e in entries if e.name == entry.name and not e.is_dir), None)
            if same is not None and not entry.is_dir:
                same.size += entry.size
                continue
            entries.append(entry)
        return entries

    def find(self, path: str) -> IsoEntry | None:
        """Запись по пути от корня (регистр букв не важен)."""
        assert self.root is not None
        lba, size = self.root
        entry = None
        for part in [p for p in path.strip("/").split("/") if p]:
            items = self.listdir(lba, size)
            entry = next((e for e in items if e.name == part), None) or \
                next((e for e in items if e.name.lower() == part.lower()), None)
            if entry is None:
                return None
            lba, size = entry.lba, entry.size
        return entry

    def read_file(self, path: str, limit: int = CONFIG_MAX) -> bytes | None:
        entry = self.find(path)
        if entry is None or entry.is_dir:
            return None
        return self._read(entry.lba * self.block, min(entry.size, limit))

    def top(self) -> list[str]:
        assert self.root is not None
        return sorted(e.name + ("/" if e.is_dir else "") for e in self.listdir(*self.root))


# --------------------------------------------------------------------------- пункты загрузчика


def _expand(text: str, variables: dict[str, str]) -> str:
    def value(match: re.Match) -> str:
        return variables.get(match.group(1) or match.group(2), "")

    return re.sub(r"\$\{(\w+)\}|\$(\w+)", value, text)


def grub_entries(text: str) -> list[dict[str, Any]]:
    """Пункты меню GRUB: {title, linux, initrd: [...]} (вложенные submenu тоже), переменные set
    подставляются в название."""
    variables: dict[str, str] = {}
    entries: list[dict[str, Any]] = []
    current: dict[str, Any] | None = None
    depth = 0
    for raw in text.splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if current is None:
            found = re.match(r'^set\s+(\w+)=\$?"([^"]*)"', line) or re.match(r"^set\s+(\w+)=\$?'([^']*)'", line) \
                or re.match(r"^set\s+(\w+)=(\S+)$", line)
            if found:
                variables[found.group(1)] = found.group(2)
                continue
            if line.startswith("menuentry ") and line.endswith("{"):
                try:
                    words = shlex.split(line[len("menuentry "):-1])
                except ValueError:
                    words = line[len("menuentry "):-1].split()
                title = " ".join(_expand(words[0], variables).split()) if words else ""
                current = {"title": title, "linux": "", "initrd": []}
                depth = 1
            continue
        depth += line.count("{") - line.count("}")
        if depth <= 0:
            if current["linux"]:
                entries.append(current)
            current = None
            continue
        words = line.split()
        if words[0] in ("linux", "linuxefi", "linux16") and len(words) > 1:
            current["linux"] = " ".join(words[1:])
        elif words[0] in ("initrd", "initrdefi", "initrd16") and len(words) > 1:
            current["initrd"] = words[1:]
    return entries


def isolinux_entries(text: str) -> list[dict[str, Any]]:
    entries: list[dict[str, Any]] = []
    current: dict[str, Any] | None = None
    for raw in text.splitlines():
        words = raw.strip().split(None, 1)
        if not words:
            continue
        key, rest = words[0].lower(), (words[1] if len(words) > 1 else "")
        if key == "label":
            current = {"title": rest, "linux": "", "initrd": []}
            entries.append(current)
        elif current is None:
            continue
        elif key == "menu" and rest.lower().startswith("label "):
            current["title"] = rest[6:].replace("^", "").strip()
        elif key in ("kernel", "linux"):
            current["linux"] = rest + (" " + current.pop("_append") if current.get("_append") else "")
        elif key == "append":
            args = []
            for word in rest.split():
                if word.startswith("initrd="):
                    current["initrd"] = [p for p in word[len("initrd="):].split(",") if p]
                else:
                    args.append(word)
            if current["linux"]:
                current["linux"] += " " + " ".join(args)
            else:
                current["_append"] = " ".join(args)
    return [e for e in entries if e["linux"]]


def _score(entry: dict[str, Any]) -> int:
    """Насколько пункт похож на обычную графическую установку Anaconda: 0 - не установщик."""
    args = entry["linux"].split()[1:]
    text = " ".join(args)
    installer = "systemd.unit=anaconda.target" in args or any(a.startswith(("inst.stage2=", "inst.repo="))
                                                              for a in args)
    if not installer:
        return 0
    score = 100
    if "inst.text" in args or "inst.cmdline" in args:
        score -= 50
    if "rd.live.check" in args:
        score -= 30
    if "nomodeset" in args or "acpi=off" in text:
        score -= 20
    return score


def _iso_path(path: str, base: str) -> str:
    """Путь файла на образе от корня: у isolinux пути без "/" - от каталога его настроек."""
    if path.startswith("/"):
        return path
    folder = base.rsplit("/", 1)[0] if "/" in base else ""
    return "/" + (folder + "/" if folder else "") + path


def pick_installer(entries: list[dict[str, Any]], config: str) -> Installer | None:
    best = None
    for entry in entries:
        score = _score(entry)
        if score and (best is None or score > best[0]):
            best = (score, entry)
    if best is None:
        return None
    entry = best[1]
    words = entry["linux"].split()
    return Installer(title=entry["title"] or "Установка", config=config, kernel=_iso_path(words[0], config),
                     initrd=[_iso_path(p, config) for p in entry["initrd"]], args=" ".join(words[1:]))


def read_iso(path: Any, owner: Any = None) -> IsoInfo:
    """Сведения об образе; ошибка открытия файла - IsoError, нет установщика - поле error."""
    if not isinstance(path, str) or not path.strip():
        raise IsoError("Нужен путь к файлу образа")
    file_path = Path(path)
    try:
        with session_user.as_user(owner):
            handle = open(file_path, "rb")
    except FileNotFoundError:
        raise IsoError(f"Нет файла: {path}") from None
    except OSError as error:
        raise IsoError(f"Файл образа не открыт: {error}") from None
    with handle:
        handle.seek(0, 2)
        size = handle.tell()
        reader = IsoReader(handle)
        info = IsoInfo(path=str(file_path), name=file_path.name, size=size, label=reader.label, uuid=reader.uuid,
                       entries=reader.top())

        def read(config: str) -> str | None:
            data = reader.read_file(config)
            return None if data is None else data.decode("utf-8", "replace")

        def find(path: str) -> int | None:
            found = reader.find(path)
            return None if found is None or found.is_dir else found.size

        return _complete(info, read, find)


def _complete(info: IsoInfo, read: Any, find: Any) -> IsoInfo:
    """Пункт установки, размеры ядра, initrd и корня живого образа: read(настройки) - текст или None,
    find(путь) - размер файла или None."""
    installer = None
    for config in GRUB_CONFIGS + ISOLINUX_CONFIGS:
        text = read(config)
        if text is None:
            continue
        items = isolinux_entries(text) if config in ISOLINUX_CONFIGS else grub_entries(text)
        installer = pick_installer(items, config)
        if installer is not None:
            break
    if installer is None:
        info.error = "На образе не найден пункт установки Anaconda (systemd.unit=anaconda.target или inst.stage2)"
        return info
    kernel = find(installer.kernel)
    if kernel is None:
        info.error = f"На образе нет ядра установщика {installer.kernel}"
        return info
    installer.kernel_size = kernel
    total = 0
    for item in installer.initrd:
        found = find(item)
        if found is None:
            info.error = f"На образе нет initrd установщика {item}"
            return info
        total += found
    if not installer.initrd:
        info.error = "У пункта установки нет initrd"
        return info
    installer.initrd_size = total
    info.installer = installer
    if any(word.startswith("root=live:") for word in installer.args.split()):
        for name in LIVE_IMAGES:
            found = find("/" + name)
            if found is not None:
                info.live_size = found
                break
    if not info.uuid:
        info.error = "У образа нет даты описателя: раздел с ним не найти по UUID"
    return info


def partition_image(item: dict[str, Any]) -> IsoInfo:
    """Образ, записанный в раздел хоста раньше (ответ install-images скрипта хоста: device, size, label, uuid,
    configs, files): пункт установки читается с раздела, файл образа на компьютере ядра не нужен."""
    device = str(item.get("device") or "")
    info = IsoInfo(path="", name=device, size=int(item.get("size") or 0), label=str(item.get("label") or ""),
                   uuid=str(item.get("uuid") or ""))
    if item.get("error"):
        info.error = "Раздел не прочитан: %s" % item["error"]
        return info
    configs = item.get("configs") if isinstance(item.get("configs"), dict) else {}
    files = item.get("files") if isinstance(item.get("files"), dict) else {}
    lowered = {str(k).lower(): int(v) for k, v in files.items() if isinstance(v, int)}

    def find(path: str) -> int | None:
        return lowered.get(("/" + path.lstrip("/")).lower())

    return _complete(info, lambda config: configs.get(config), find)


# --------------------------------------------------------------------------- параметры ядра


def _netmask(prefix: int) -> str:
    prefix = max(0, min(32, int(prefix)))
    value = (0xFFFFFFFF << (32 - prefix)) & 0xFFFFFFFF if prefix else 0
    return ".".join(str((value >> shift) & 0xFF) for shift in (24, 16, 8, 0))


def installer_args(args: str, lang: str, network: dict[str, Any], ram: bool = False) -> str:
    """Параметры ядра установщика: корень и источник - раздел с образом по UUID (метка UUID_MARK),
    язык, графический установщик (anaconda.target; экран - Xvnc на локальном сокете и TLS для ядра из
    initrd install-boot, без inst.vnc и пароля) и сеть тем же адресом и картой, что у хоста сейчас. Карта выбирается по MAC
    (BOOTIF), без переименования: ifname= установщик переносит в новую систему, и карта там получала бы
    чужое имя. Имя компьютера не задаётся: его выбирает установщик (или сценарий установки образа). ram - корень живого образа
    копируется в память при загрузке (rd.live.ram=1): раздел образа после этого не нужен, установщик
    может стереть весь диск."""
    if ram and not any(word.startswith("root=live:") for word in args.split()):
        raise IsoError("Загрузка в память - только у живого образа (root=live:)")
    if lang not in LANGS:
        raise IsoError(f"Неизвестный язык: {lang}")
    for key in ("mac", "address", "prefix"):
        if not network.get(key):
            raise IsoError("Нет сведений о сети хоста")
    words = []
    for word in args.split():
        key = word.split("=", 1)[0]
        if "$" in word or key in DROP_KEYS or word in DROP_WORDS:
            continue
        if key == "root" and word.startswith("root=live:"):
            word = "root=live:UUID=" + UUID_MARK
        elif key in ("inst.stage2", "inst.repo"):
            value = word.split("=", 1)[1]
            if value.startswith(("hd:", "cdrom")) or value == "cdrom":
                word = f"{key}=hd:UUID={UUID_MARK}"
        if not ARG_RE.match(word):
            raise IsoError(f"Параметр пункта установки не поддерживается: {word}")
        words.append(word)
    if not any(w.startswith(("root=", "inst.stage2=", "inst.repo=")) for w in words):
        words.append("inst.stage2=hd:UUID=" + UUID_MARK)
    mac = str(network["mac"]).lower()
    if not re.fullmatch(r"(?:[0-9a-f]{2}:){5}[0-9a-f]{2}", mac):
        raise IsoError(f"Неверный MAC сетевой карты: {mac}")
    gateway = str(network.get("gateway") or "")
    words += [f"inst.lang={lang}.UTF-8", f"locale.LANG={lang}.UTF-8", f"locale.LANGUAGE={lang}.UTF-8",
              "inst.graphical", "systemd.unit=anaconda.target", "rd.neednet=1",
              "BOOTIF=01-" + mac.replace(":", "-"),
              f"ip={network['address']}::{gateway}:{_netmask(int(network['prefix']))}:::none"]
    if ram:
        words.append("rd.live.ram=1")
    return " ".join(words)
