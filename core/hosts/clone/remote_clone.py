"""Клонирование разделов: скрипт хоста (источник и цели).

Выполняется на хосте от root, только стандартная библиотека (Python 3.8+). Короткие команды
ядро передаёт текстом через stdin ("python3 -I -c <загрузчик> <команда>"), потоковые запускают
установленный файл /run/dno-tool/clone/dno-clone.py (stdin или stdout заняты данными).
Ответ - одна строка "DNOCLONE|<json>", в stderr - строки хода "DNOCLONE-PROGRESS|готово|всего",
этапа "DNOCLONE-PHASE|текст" и ошибки "DNOCLONE-ERROR|текст".

Команды:
- inspect - диски, таблицы разделов, свободные области, разделы с занятостью и доступностью;
- lease <op> <секунд> / unlease <op> - замок хоста на время операции;
- prepare <json> - шаги цели: новая таблица GPT, сжатие btrfs на лету, создание и замена
  разделов, файловые системы (dry_run - только список команд);
- send <json> - поток tar раздела источника в stdout (со сжатием);
- receive <json> - приём потока в новую ФС цели, правка fstab внутри копии;
- finalize <json> - fstab самой цели (замены, новые точки, swap), снятие замка;
- authorize-add/authorize-remove, direct-entry, send-direct - прямая передача источник -> цели
  по временному ключу root (принудительная команда, параметры приёма только из jobs.json цели);
- undo <json> - убрать разделы неудавшейся операции (созданные удалить, заменённые очистить);
- cancel <op> - остановить процессы операции и убрать её монтирования и снимки;
- offline-prepare <json> - подготовка перезагрузки цели: временный initramfs с хуком сжатия ext
  до монтирования корня, отключение точек fstab на одну загрузку (noauto с меткой операции),
  таймер-страховка, который всё возвращает, если операция не закончилась;
- offline-restore <json> - после перезагрузки: прежние образы initramfs на место, итоги хука;
- offline-abort <json> - вернуть всё, что сделала подготовка перезагрузки;
- reboot - перезагрузить хост через несколько секунд (ответ уходит раньше);
- boot-id - номер текущей загрузки.

Смонтированные разделы не изменяются, кроме сжатия btrfs на лету и замены раздела, который
отключается на лету (точки не из LIVE_BLOCKED, без процессов внутри).
"""

import base64
import json
import os
import posixpath
import re
import shutil
import signal
import subprocess
import sys
import threading
import time

MARK = "DNOCLONE|"
PROGRESS_MARK = "DNOCLONE-PROGRESS|"
PHASE_MARK = "DNOCLONE-PHASE|"
ERROR_MARK = "DNOCLONE-ERROR|"
TARGET_MARK = "DNOCLONE-TARGET|"
RUN_DIR = "/run/dno-tool/clone"
INSTALLED = RUN_DIR + "/dno-clone.py"
LEASE = RUN_DIR + "/lease.json"
SNAPSHOTS_LOCK = "/run/dno-tool/snapshots/host.lock"
KEY_TAG = "dno-clone:"
AUTHORIZED = "/root/.ssh/authorized_keys"
SUPPORTED = ("ext2", "ext3", "ext4", "xfs", "btrfs", "vfat")
# Точки, без которых работающая система не обходится: их не отключают на лету.
LIVE_BLOCKED = ("/", "/boot", "/boot/efi", "/efi", "/usr", "/var", "/tmp")
# Точки, которые не заменяются и с перезагрузкой: корень, /usr (его монтирует initramfs), загрузчик.
REBOOT_BLOCKED = ("/", "/boot", "/boot/efi", "/efi", "/usr")
# Метка операции в параметрах строки fstab, отключённой на одну загрузку.
HIDE_TAG = "x-dno-clone="
INITRD_NAMES = ("/boot/initrd-{k}.img", "/boot/initramfs-{k}.img", "/boot/initrd.img-{k}")
HOOK_TARGET = "/lib/dracut/hooks/pre-mount/40-dno-clone.sh"
JOBS_TARGET = "/etc/dno-clone.jobs"
GUARD_DIR = "/etc/dno-clone"
UNIT_DIR = "/etc/systemd/system"
OFFLINE_TOOLS = ("dracut", "e2fsck", "resize2fs", "sfdisk", "partx", "blkid", "systemctl")
INITRD_INSTALL = "e2fsck resize2fs sfdisk partx blkid udevadm readlink basename cat tail grep sed mv mkdir"
GUARD_DELAY = "30min"
MIB = 1024 * 1024
CHUNK = 1024 * 1024
OP_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z_-]{0,63}$")
JOB_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z_-]{0,63}$")
# Типы разделов без данных или с особой ролью.
ESP_GUID = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
BIOS_GRUB_GUID = "21686148-6449-6e6f-744e-656564454649"
EXTENDED_TYPES = ("5", "f", "85", "0x5", "0xf", "0x85")
GPT_TYPES = {
    "linux": "0FC63DAF-8483-4772-8E79-3D69D8477DE4",
    "swap": "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F",
    "efi": "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
    "fat": "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
}
DOS_TYPES = {"linux": "83", "swap": "82", "efi": "ef", "fat": "c"}
# Каталоги живого корня, содержимое которых не копируется.
LIVE_EXCLUDES = ("./proc/*", "./sys/*", "./dev/*", "./run/*", "./tmp/*")
ALWAYS_EXCLUDES = ("./.dno-clone-*", "./.dno-snapshots", "./lost+found/*")
SKIP_SUBVOLS = (".snapshots", ".dno-snapshots")
REASONS = {
    "LVM2_member": "Физический том LVM",
    "linux_raid_member": "Участник программного RAID",
    "crypto_LUKS": "Зашифрованный раздел LUKS",
}


class OpError(Exception):
    """Ошибка операции с понятным текстом для окна."""


# --- Общие помощники ------------------------------------------------------------------------


def read_text(path, default=""):
    try:
        with open(path, encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return default


def read_json(path):
    try:
        with open(path, encoding="utf-8") as handle:
            value = json.load(handle)
        return value if isinstance(value, dict) else None
    except (OSError, ValueError):
        return None


def write_json(path, data, mode=0o600):
    tmp = "%s.%d.tmp" % (path, os.getpid())
    with open(tmp, "w", encoding="utf-8") as handle:
        json.dump(data, handle, ensure_ascii=False)
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def run(command, timeout=600, check=True, stdin=None):
    """Команда без оболочки; ошибка - OpError с концом вывода."""
    env = dict(os.environ, LC_ALL="C", LANG="C")
    try:
        result = subprocess.run(command, input=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                universal_newlines=True, timeout=timeout, env=env)
    except FileNotFoundError:
        raise OpError("Не найдена программа %s" % command[0])
    except subprocess.TimeoutExpired:
        raise OpError("Команда %s не завершилась за %d с" % (command[0], timeout))
    if check and result.returncode != 0:
        tail = (result.stderr or result.stdout or "").strip().splitlines()[-3:]
        raise OpError("%s: %s" % (" ".join(command[:3]), " ".join(tail) or "код %d" % result.returncode))
    return result


def emit(mark, text):
    sys.stderr.write(mark + text.replace("\n", " ") + "\n")
    sys.stderr.flush()


def emit_progress(done, total):
    emit(PROGRESS_MARK, "%d|%d" % (max(0, int(done)), max(0, int(total))))


def phase(text):
    emit(PHASE_MARK, text)


def reply(data, code=0):
    sys.stdout.write(MARK + json.dumps(data, ensure_ascii=False) + "\n")
    sys.stdout.flush()
    return code


def decode_arg(value):
    try:
        data = json.loads(base64.b64decode(value.encode("ascii")).decode("utf-8"))
    except (ValueError, UnicodeDecodeError):
        raise OpError("Неверные параметры команды")
    if not isinstance(data, dict):
        raise OpError("Неверные параметры команды")
    return data


def check_op(op):
    if not isinstance(op, str) or not OP_RE.match(op):
        raise OpError("Неверный номер операции")
    return op


def op_dir(op):
    path = posixpath.join(RUN_DIR, check_op(op))
    os.makedirs(path, 0o700, exist_ok=True)
    return path


def which(name):
    return shutil.which(name, path=os.environ.get("PATH", "") + ":/usr/sbin:/sbin:/usr/bin:/bin")


def is_true(value):
    return value in (True, 1, "1", "true", "True")


def as_int(value, default=0):
    try:
        return int(value)
    except (TypeError, ValueError):
        return default


# --- Разбор системных файлов ---------------------------------------------------------------


def _unescape(value):
    return re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), value)


def parse_mountinfo(text):
    """Точки монтирования: majmin, root, target, fstype, source, ro."""
    mounts = []
    for line in text.splitlines():
        parts = line.split()
        if "-" not in parts:
            continue
        sep = parts.index("-")
        if sep < 6 or len(parts) < sep + 3:
            continue
        options = parts[5].split(",")
        mounts.append({
            "majmin": parts[2],
            "root": _unescape(parts[3]),
            "target": _unescape(parts[4]),
            "fstype": parts[sep + 1],
            "source": _unescape(parts[sep + 2]),
            "ro": "ro" in options,
        })
    return mounts


def mounts_of(mounts, path, majmin):
    """Монтирования раздела: по номеру устройства, а у btrfs (номер анонимный) - по пути источника."""
    real = os.path.realpath(path) if path else ""
    return [m for m in mounts if (majmin and m["majmin"] == majmin) or (path and m["source"] in (path, real))]


def parse_fstab(text):
    entries = []
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) < 3:
            continue
        entries.append({"spec": parts[0], "file": _unescape(parts[1]), "vfstype": parts[2]})
    return entries


def parse_swaps(text):
    """Активные разделы подкачки (пути устройств)."""
    result = []
    for line in text.splitlines()[1:]:
        parts = line.split()
        if parts and parts[1:2] == ["partition"]:
            result.append(_unescape(parts[0]))
    return result


def _flag(value):
    if isinstance(value, bool):
        return value
    return str(value).strip() in ("1", "true")


def parse_lsblk(text):
    """Вывод "lsblk -J -b -p": плоский список узлов с родителем и детьми."""
    try:
        data = json.loads(text)
    except ValueError:
        raise OpError("lsblk вернул неверный JSON")
    nodes = []

    def walk(items, parent):
        for item in items or []:
            if not isinstance(item, dict):
                continue
            mounts = item.get("mountpoints")
            if mounts is None:
                mounts = [item.get("mountpoint")]
            node = {
                "path": item.get("path") or item.get("name") or "",
                "majmin": item.get("maj:min") or "",
                "type": item.get("type") or "",
                "size": as_int(item.get("size")),
                "fstype": item.get("fstype") or "",
                "label": item.get("label") or "",
                "uuid": item.get("uuid") or "",
                "partuuid": (item.get("partuuid") or "").lower(),
                "partlabel": item.get("partlabel") or "",
                "parttype": (item.get("parttype") or "").lower(),
                "mountpoints": [m for m in mounts if m],
                "ro": _flag(item.get("ro", False)),
                "rm": _flag(item.get("rm", False)),
                "model": (item.get("model") or "").strip(),
                "serial": (item.get("serial") or "").strip(),
                "sector": as_int(item.get("log-sec"), 512) or 512,
                "parent": parent,
                "children": [],
            }
            nodes.append(node)
            walk(item.get("children"), node["path"])
    walk(data.get("blockdevices"), "")
    by_path = {}
    for node in nodes:
        by_path.setdefault(node["path"], node)
    for node in nodes:
        if node["parent"] in by_path and node["path"] not in by_path[node["parent"]]["children"]:
            by_path[node["parent"]]["children"].append(node["path"])
    return nodes


def parse_sfdisk(text):
    """Вывод "sfdisk -J": таблица и разделы (в секторах)."""
    try:
        table = json.loads(text).get("partitiontable") or {}
    except (ValueError, AttributeError):
        return None
    if not isinstance(table, dict) or not table.get("label"):
        return None
    parts = []
    for item in table.get("partitions") or []:
        node = item.get("node") or ""
        match = re.search(r"(\d+)$", node)
        parts.append({
            "node": node,
            "number": int(match.group(1)) if match else 0,
            "start": as_int(item.get("start")),
            "size": as_int(item.get("size")),
            "type": str(item.get("type") or "").lower(),
            "uuid": str(item.get("uuid") or "").lower(),
            "name": item.get("name") or "",
        })
    return {
        "label": table.get("label"),
        "id": str(table.get("id") or ""),
        "firstlba": as_int(table.get("firstlba")),
        "lastlba": as_int(table.get("lastlba")),
        "sectorsize": as_int(table.get("sectorsize"), 0),
        "partitions": parts,
    }


def align_up(value, step):
    return (value + step - 1) // step * step


def align_down(value, step):
    return value // step * step


def free_regions(table, disk_bytes, sector):
    """Свободные области диска в байтах (выравнивание 1 МиБ, не меньше 8 МиБ).

    У dos логические разделы и место внутри расширенного не учитываются."""
    step = MIB
    total = disk_bytes // sector
    if table is None:
        first, last = MIB // sector, total - MIB // sector - 1
        used = []
    else:
        if table["label"] == "gpt":
            first = table["firstlba"] or 34
            last = table["lastlba"] or total - 34
        else:
            first, last = 1, total - 1
        used = sorted((p["start"], p["start"] + p["size"] - 1) for p in table["partitions"]
                      if table["label"] != "dos" or p["number"] <= 4)
    regions = []
    cursor = first
    for start, end in used + [(last + 1, last + 1)]:
        if start > cursor:
            begin = align_up(cursor * sector, step)
            finish = align_down((min(start - 1, last) + 1) * sector, step)
            if finish - begin >= 8 * MIB:
                regions.append({"start": begin, "size": finish - begin})
        cursor = max(cursor, end + 1)
    return regions


def partition_path(disk, number):
    base = disk.rstrip("/")
    return "%s%s%d" % (base, "p" if base[-1:].isdigit() else "", number)


def fstab_mount(entries, part):
    for entry in entries:
        spec = entry["spec"]
        key, _, value = spec.partition("=")
        if key == "UUID" and value and value.lower() == part["uuid"].lower():
            return entry["file"]
        if key == "PARTUUID" and value and value.lower() == part["partuuid"]:
            return entry["file"]
        if key == "LABEL" and value and value == part["label"]:
            return entry["file"]
        if key == "PARTLABEL" and value and value == part["partlabel"]:
            return entry["file"]
        if spec == part["path"]:
            return entry["file"]
        if part["uuid"] and spec == "/dev/disk/by-uuid/" + part["uuid"]:
            return entry["file"]
        if part["partuuid"] and spec == "/dev/disk/by-partuuid/" + part["partuuid"]:
            return entry["file"]
    return ""


def classify(part):
    """Доступность раздела для копирования: (available, reason, method, warnings, swap)."""
    fstype = part["fstype"]
    warnings = []
    if part.get("extended"):
        return False, "Расширенный раздел", "", warnings, False
    if part["parttype"] == BIOS_GRUB_GUID:
        return False, "Раздел загрузчика BIOS", "", warnings, False
    if part.get("holders"):
        return False, "Раздел используется (device-mapper)", "", warnings, False
    if fstype in REASONS:
        return False, REASONS[fstype], "", warnings, False
    if fstype == "swap":
        return False, "Раздел подкачки: на цели можно создать такой же", "", warnings, True
    if not fstype:
        return False, "Файловая система не распознана", "", warnings, False
    if fstype not in SUPPORTED:
        return False, "Неподдерживаемая ФС: %s" % fstype, "", warnings, False
    if fstype == "btrfs" and part.get("btrfs_devices", 1) > 1:
        return False, "btrfs на нескольких устройствах", "", warnings, False
    if part.get("mount_error"):
        return False, "Не монтируется: %s" % part["mount_error"], "", warnings, False
    if not part["mountpoints"]:
        return True, "", "ro-mount", warnings, False
    if part.get("mounted_ro"):
        return True, "", "mounted-ro", warnings, False
    if fstype == "btrfs":
        return True, "", "snapshot", warnings, False
    warnings.append("Раздел смонтирован на запись: файлы, которые меняются во время копирования, "
                    "могут попасть в копию несогласованными")
    return True, "", "live", warnings, False


def shrink_reason(part):
    """Можно ли уменьшить раздел без перезагрузки; пустая причина - можно."""
    fstype = part["fstype"]
    if fstype == "btrfs":
        if part.get("btrfs_devices", 1) > 1:
            return "btrfs на нескольких устройствах"
        if not part["mountpoints"] or part.get("mounted_ro"):
            return "btrfs уменьшается на лету только смонтированным на запись"
        return ""
    if fstype in ("ext2", "ext3", "ext4"):
        return "Сжатие ext4 смонтированного раздела - режим с перезагрузкой (этап 2)" if part["mountpoints"] \
            else "Сжатие несмонтированного ext4 - режим с перезагрузкой (этап 2)"
    if fstype == "xfs":
        return "XFS нельзя уменьшить"
    return "Эту ФС нельзя уменьшить"


def build_inventory(nodes, tables, mountinfo, swaps, fstab, holders=None):
    """Диски и разделы по выводу lsblk и sfdisk без обращений к системе (для проверки)."""
    holders = holders or {}
    mounts = parse_mountinfo(mountinfo)
    active_swaps = set(parse_swaps(swaps))
    entries = parse_fstab(fstab)
    by_path = {node["path"]: node for node in nodes}
    disks = []
    for node in nodes:
        if node["type"] != "disk" or node["parent"]:
            continue
        name = posixpath.basename(node["path"])
        if name.startswith(("zram", "loop", "ram", "fd", "sr")):
            continue
        table = tables.get(node["path"])
        sector = (table or {}).get("sectorsize") or node["sector"]
        disk = {
            "path": node["path"], "model": node["model"], "serial": node["serial"], "size": node["size"],
            "sector": sector, "table": table["label"] if table else "none", "table_id": table["id"] if table else "",
            "removable": node["rm"], "ro": node["ro"], "usable": True, "reason": "", "new_table": False,
            "primary": 0, "extended": False, "free": [], "partitions": [],
        }
        children = [by_path[path] for path in node["children"] if path in by_path]
        parts = [child for child in children if child["type"] == "part"]
        others = [child for child in children if child["type"] != "part"]
        if node["rm"]:
            disk.update(usable=False, reason="Съёмный диск")
        elif node["ro"]:
            disk.update(usable=False, reason="Диск только для чтения")
        elif table is None and (node["fstype"] or others or parts):
            disk.update(usable=False, reason="На диске нет таблицы разделов (ФС, LVM или RAID на всём диске)")
        elif others or holders.get(node["path"]):
            disk.update(usable=False, reason="Диск используется целиком (LVM, RAID или device-mapper)")
        sfparts = {p["node"]: p for p in (table or {}).get("partitions") or []}
        for child in parts:
            info = sfparts.get(child["path"], {})
            found = re.search(r"(\d+)$", child["path"])
            number = info.get("number") or (int(found.group(1)) if found else 0)
            ptype = info.get("type") or child["parttype"]
            majmin = child["majmin"]
            own = mounts_of(mounts, child["path"], majmin)
            targets = sorted(set(m["target"] for m in own))
            part = {
                "key": child["path"], "path": child["path"], "disk": node["path"], "number": number,
                "start": info.get("start", 0) * sector, "size": child["size"] or info.get("size", 0) * sector,
                "type": ptype, "parttype": child["parttype"] or ptype, "partlabel": child["partlabel"],
                "partuuid": child["partuuid"] or info.get("uuid", ""), "fstype": child["fstype"],
                "label": child["label"], "uuid": child["uuid"], "majmin": majmin, "mountpoints": targets,
                "mounted_ro": bool(own) and all(m["ro"] for m in own),
                "swap_active": child["path"] in active_swaps,
                "holders": sorted(set(child["children"]) | set(holders.get(child["path"], []))),
                "extended": disk["table"] == "dos" and ptype in EXTENDED_TYPES,
                "logical": disk["table"] == "dos" and number > 4,
                "used": None, "avail": None,
            }
            part["fstab_mount"] = fstab_mount(entries, part)
            part["system"] = "/" in targets
            esp = part["parttype"] == ESP_GUID or ptype in ("ef", "0xef")
            part["role"] = ("system" if part["system"] else "swap" if part["fstype"] == "swap"
                            else "efi" if esp or "/boot/efi" in targets else "boot" if "/boot" in targets else "data")
            disk["partitions"].append(part)
            if disk["table"] == "dos":
                if part["extended"]:
                    disk["extended"] = True
                if number <= 4:
                    disk["primary"] += 1
        disk["partitions"].sort(key=lambda p: (p["start"], p["number"]))
        if disk["usable"]:
            if table is None:
                disk["new_table"] = True
            disk["free"] = free_regions(table, node["size"], sector)
        disks.append(disk)
    return disks


def finish_partition(part):
    """Доступность и возможность сжатия по уже собранной занятости."""
    available, reason, method, warnings, swap = classify(part)
    part.update(available=available, reason=reason, method=method, warnings=warnings, swap=swap)
    part["shrink_reason"] = shrink_reason(part)
    part["can_shrink_online"] = not part["shrink_reason"]
    part.pop("mount_error", None)
    return part


# --- Анализ хоста ---------------------------------------------------------------------------

LSBLK_COLUMNS = "NAME,PATH,MAJ:MIN,TYPE,SIZE,FSTYPE,LABEL,UUID,PARTUUID,PARTLABEL,PARTTYPE,%s,RO,RM,MODEL,SERIAL,LOG-SEC"


def lsblk_nodes():
    last = ""
    for mounts in ("MOUNTPOINTS", "MOUNTPOINT"):
        result = run(["lsblk", "-J", "-b", "-p", "-o", LSBLK_COLUMNS % mounts], timeout=60, check=False)
        if result.returncode == 0:
            return parse_lsblk(result.stdout)
        last = (result.stderr or "").strip()
    raise OpError("lsblk: %s" % (last or "ошибка"))


def sfdisk_table(disk):
    result = run(["sfdisk", "-J", disk], timeout=60, check=False)
    return parse_sfdisk(result.stdout) if result.returncode == 0 else None


def sys_holders(path):
    name = posixpath.basename(path)
    try:
        return sorted(os.listdir("/sys/class/block/%s/holders" % name))
    except OSError:
        return []


def statvfs_usage(path):
    try:
        stat = os.statvfs(path)
    except OSError:
        return None, None
    return (stat.f_blocks - stat.f_bfree) * stat.f_frsize, stat.f_bavail * stat.f_frsize


def ro_mount_options(fstype):
    return {"ext2": "ro", "ext3": "ro,noload", "ext4": "ro,noload", "xfs": "ro,norecovery",
            "btrfs": "ro", "vfat": "ro"}.get(fstype, "ro")


class TempMount:
    """Временное монтирование в каталоге операции; размонтирование при выходе."""

    def __init__(self, device, path, options, fstype=None):
        self.device, self.path, self.options, self.fstype = device, path, options, fstype
        self.mounted = False

    def __enter__(self):
        os.makedirs(self.path, 0o700, exist_ok=True)
        command = ["mount", "-o", self.options]
        if self.fstype:
            command += ["-t", self.fstype]
        run(command + [self.device, self.path], timeout=120)
        self.mounted = True
        return self.path

    def __exit__(self, *exc):
        self.close()

    def close(self):
        if self.mounted:
            if run(["umount", self.path], timeout=120, check=False).returncode != 0:
                run(["umount", "-l", self.path], timeout=60, check=False)
            self.mounted = False
        try:
            os.rmdir(self.path)
        except OSError:
            pass


def btrfs_devices(device):
    result = run(["btrfs", "filesystem", "show", device], timeout=60, check=False)
    count = len(re.findall(r"^\s*devid\s+\d+", result.stdout, re.M))
    return count or 1


def btrfs_usage(mount):
    """Выделено и размер устройства btrfs (одно устройство)."""
    result = run(["btrfs", "filesystem", "usage", "-b", mount], timeout=60, check=False)
    values = {}
    for key, name in (("Device allocated", "allocated"), ("Device size", "device_size")):
        match = re.search(r"%s:\s+(\d+)" % key, result.stdout)
        if match:
            values[name] = int(match.group(1))
    return values


def parse_subvolumes(list_text, default_text):
    """Подтома (пути от верхнего тома), подтом по умолчанию и пропущенные хранилища снимков."""
    paths = []
    skipped = []
    for line in list_text.splitlines():
        match = re.search(r"\spath\s+(.+)$", line)
        if not match:
            continue
        path = match.group(1).strip()
        if path.startswith("<FS_TREE>/"):
            path = path[len("<FS_TREE>/"):]
        parts = path.split("/")
        if any(part.startswith(".dno-clone-") for part in parts):
            continue
        if any(part in SKIP_SUBVOLS for part in parts):
            skipped.append(path)
            continue
        paths.append(path)
    default = ""
    match = re.search(r"\spath\s+(.+)$", default_text.strip())
    if match and "FS_TREE" not in default_text:
        default = match.group(1).strip()
    paths.sort(key=lambda p: (p.count("/"), p))
    return paths, default, skipped


def btrfs_subvolumes(top):
    listing = run(["btrfs", "subvolume", "list", top], timeout=120, check=False).stdout
    default = run(["btrfs", "subvolume", "get-default", top], timeout=60, check=False).stdout
    return parse_subvolumes(listing, default)


def tool_flags():
    names = ("tar", "zstd", "gzip", "pigz", "sfdisk", "partx", "resizepart", "wipefs", "blkid", "udevadm",
             "mkfs.ext2", "mkfs.ext3", "mkfs.ext4", "mkfs.xfs", "mkfs.btrfs", "mkfs.vfat", "mkswap",
             "btrfs", "ssh", "systemd-run", "findmnt", "swapon", "dracut", "e2fsck", "resize2fs", "systemctl")
    tools = {name.replace(".", "_").replace("-", "_"): bool(which(name)) for name in names}
    if not tools["mkfs_vfat"] and which("mkfs.fat"):
        tools["mkfs_vfat"] = True
    help_text = run(["tar", "--help"], timeout=30, check=False).stdout if tools["tar"] else ""
    tools["tar_xattrs"] = "--xattrs" in help_text
    tools["tar_acls"] = "--acls" in help_text
    sfdisk_help = run(["sfdisk", "--help"], timeout=30, check=False).stdout if tools["sfdisk"] else ""
    tools["sfdisk_no_tell"] = "--no-tell-kernel" in sfdisk_help
    return tools


def sshd_info():
    info = {"permitrootlogin": "", "authorizedkeysfile": "", "openssh": ""}
    sshd = which("sshd")
    if sshd:
        result = run([sshd, "-T"], timeout=30, check=False)
        for line in result.stdout.splitlines():
            key, _, value = line.partition(" ")
            if key in ("permitrootlogin", "authorizedkeysfile"):
                info[key] = value.strip()
    if which("ssh"):
        result = run(["ssh", "-V"], timeout=30, check=False)
        match = re.search(r"OpenSSH_(\d+\.\d+)", (result.stderr or "") + (result.stdout or ""))
        if match:
            info["openssh"] = match.group(1)
    return info


def addresses():
    result = run(["ip", "-o", "addr", "show", "scope", "global"], timeout=30, check=False)
    found = []
    for line in result.stdout.splitlines():
        match = re.search(r"\sinet6?\s+([0-9a-fA-F:.]+)/", line)
        if match and match.group(1) not in found:
            found.append(match.group(1))
    return found


def lease_holder():
    current = read_json(LEASE)
    if current and as_int(current.get("expires")) > time.time():
        return str(current.get("op") or "")
    return ""


def snapshots_busy():
    import fcntl

    if not os.path.exists(SNAPSHOTS_LOCK):
        return False
    with open(SNAPSHOTS_LOCK, "a") as handle:
        try:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            return True
        fcntl.flock(handle, fcntl.LOCK_UN)
    return False


def enrich(disks, mountinfo_text):
    """Занятость разделов, btrfs и временное монтирование несмонтированных ФС."""
    mounts = parse_mountinfo(mountinfo_text)
    scratch = posixpath.join(RUN_DIR, "inspect-%d" % os.getpid())
    for disk in disks:
        for part in disk["partitions"]:
            fstype = part["fstype"]
            if fstype not in SUPPORTED or part["extended"] or part["holders"]:
                continue
            if fstype == "btrfs":
                part["btrfs_devices"] = btrfs_devices(part["path"])
                if part["btrfs_devices"] > 1:
                    continue
            if part["mountpoints"]:
                own = mounts_of(mounts, part["path"], part["majmin"])
                part["used"], part["avail"] = statvfs_usage(own[0]["target"] if own else part["mountpoints"][0])
                if fstype == "btrfs":
                    try:
                        options = "subvolid=5" + (",ro" if part["mounted_ro"] else "")
                        with TempMount(part["path"], scratch, options) as top:
                            part.update(btrfs_usage(top))
                            subvols, default, skipped = btrfs_subvolumes(top)
                            part["btrfs"] = {"subvolumes": subvols, "default": default, "skipped": skipped}
                    except OpError as error:
                        part["mount_error"] = str(error)
                continue
            try:
                options = ro_mount_options(fstype) + (",subvolid=5" if fstype == "btrfs" else "")
                with TempMount(part["path"], scratch, options, fstype) as path:
                    part["used"], part["avail"] = statvfs_usage(path)
                    if fstype == "btrfs":
                        part.update(btrfs_usage(path))
                        subvols, default, skipped = btrfs_subvolumes(path)
                        part["btrfs"] = {"subvolumes": subvols, "default": default, "skipped": skipped}
            except OpError as error:
                part["mount_error"] = str(error)
        for part in disk["partitions"]:
            finish_partition(part)
            skipped = (part.get("btrfs") or {}).get("skipped") or []
            if skipped:
                part["warnings"].append("Подтома снимков не копируются: " + ", ".join(skipped))


def strip_stale_keys(lines, holder):
    """Строки временных ключей операций без живого замка: (оставшиеся строки, номера операций)."""
    keep, removed = [], []
    for line in lines:
        match = re.search(r"\s" + re.escape(KEY_TAG) + r"([0-9A-Za-z_-]+)\s*$", line)
        if match and match.group(1) != holder:
            removed.append(match.group(1))
            continue
        keep.append(line)
    return keep, removed


def cleanup_stale_keys():
    try:
        with open(AUTHORIZED, encoding="utf-8") as handle:
            lines = handle.read().splitlines(True)
    except OSError:
        return []
    keep, removed = strip_stale_keys(lines, lease_holder())
    if removed:
        write_authorized(keep)
    return removed


def inspect():
    nodes = lsblk_nodes()
    tables = {}
    holders = {}
    for node in nodes:
        if node["type"] == "disk":
            tables[node["path"]] = sfdisk_table(node["path"])
        held = sys_holders(node["path"])
        if held:
            holders[node["path"]] = held
    mountinfo = read_text("/proc/self/mountinfo")
    fstab = read_text("/etc/fstab")
    disks = build_inventory(nodes, tables, mountinfo, read_text("/proc/swaps"), fstab, holders)
    enrich(disks, mountinfo)
    return {
        "fstab_mounts": [entry["file"] for entry in parse_fstab(fstab)],
        "boot_id": read_text("/proc/sys/kernel/random/boot_id").strip(),
        "hostname": read_text("/etc/hostname").strip() or os.uname()[1],
        "addresses": addresses(),
        "tools": tool_flags(),
        "sshd": sshd_info(),
        "busy": {"clone": lease_holder(), "snapshots": snapshots_busy()},
        "disks": disks,
        "stale_keys": cleanup_stale_keys(),
        "offline": offline_support(),
    }


# --- Замок хоста ------------------------------------------------------------------------------


class FileLock:
    def __init__(self, path):
        self.path = path
        self.handle = None

    def __enter__(self):
        import fcntl

        os.makedirs(posixpath.dirname(self.path), 0o755, exist_ok=True)
        self.handle = open(self.path, "a")
        fcntl.flock(self.handle, fcntl.LOCK_EX)
        return self

    def __exit__(self, *exc):
        self.handle.close()


def lease(op, ttl):
    check_op(op)
    with FileLock(posixpath.join(RUN_DIR, "lease.lock")):
        holder = lease_holder()
        if holder and holder != op:
            raise OpError("Хост занят другой операцией клонирования")
        if snapshots_busy():
            raise OpError("На хосте идёт операция «Снимков ФС»")
        write_json(LEASE, {"op": op, "expires": int(time.time()) + max(60, min(int(ttl), 86400))})
    return {"op": op}


def unlease(op):
    check_op(op)
    with FileLock(posixpath.join(RUN_DIR, "lease.lock")):
        if lease_holder() in (op, ""):
            try:
                os.unlink(LEASE)
            except OSError:
                pass
    return {"op": op}


# --- Разметка цели ----------------------------------------------------------------------------


def node_majmin(path):
    try:
        st = os.stat(path)
    except OSError:
        return ""
    return "%d:%d" % (os.major(st.st_rdev), os.minor(st.st_rdev))


def device_busy(path):
    """Причина, по которой раздел нельзя трогать, или пустая строка."""
    majmin = node_majmin(path)
    if not majmin:
        return "Нет устройства %s" % path
    for mount in mounts_of(parse_mountinfo(read_text("/proc/self/mountinfo")), path, majmin):
        return "Раздел %s смонтирован (%s)" % (path, mount["target"])
    swaps = parse_swaps(read_text("/proc/swaps"))
    if path in swaps or os.path.realpath(path) in swaps:
        return "Раздел %s используется как swap" % path
    if sys_holders(path):
        return "Раздел %s используется (device-mapper)" % path
    return ""


def mount_blocked(target, blocked):
    """Точка из списка или внутри неё (корень - только сам корень)."""
    for item in blocked:
        if target == item or (item != "/" and target.startswith(item + "/")):
            return True
    return False


def mount_users(target, limit=6):
    """Процессы с открытыми файлами, рабочим каталогом или программой внутри target."""
    found = []
    prefix = target.rstrip("/") + "/"
    me = os.getpid()
    try:
        names = os.listdir("/proc")
    except OSError:
        return found
    for name in names:
        if not name.isdigit() or int(name) == me:
            continue
        base = "/proc/" + name
        paths = []
        for link in ("cwd", "root", "exe"):
            try:
                paths.append(os.readlink(base + "/" + link))
            except OSError:
                pass
        try:
            for fd in os.listdir(base + "/fd"):
                try:
                    paths.append(os.readlink(base + "/fd/" + fd))
                except OSError:
                    pass
        except OSError:
            pass
        if any(p == target or p.startswith(prefix) for p in paths):
            found.append("%s (%s)" % (read_text(base + "/comm").strip() or "?", name))
            if len(found) >= limit:
                break
    return found


def unmount_live(device, planned, dry):
    """Отключить смонтированный раздел цели перед заменой; ответ - команды.

    Отказ, если точка нужна системе, монтирования не совпали с планом, внутри смонтировано
    другое устройство или раздел занят процессами (их имена - в причине).
    """
    mounts = parse_mountinfo(read_text("/proc/self/mountinfo"))
    own = mounts_of(mounts, device, node_majmin(device))
    targets = sorted(set(m["target"] for m in own), key=lambda t: (-t.count("/"), t))
    commands = ["umount %s" % t for t in targets]
    for target in targets:
        if mount_blocked(target, LIVE_BLOCKED):
            raise OpError("%s смонтирован в %s: эту точку нельзя отключить на лету" % (device, target))
        if target not in planned:
            raise OpError("%s смонтирован в %s, а при анализе этого не было: повторите анализ" % (device, target))
        inner = [m["target"] for m in mounts if m["target"].startswith(target.rstrip("/") + "/") and m not in own]
        if inner:
            raise OpError("Внутри %s смонтировано другое устройство (%s)" % (target, inner[0]))
    if dry or not targets:
        return commands
    for target in targets:
        users = mount_users(target)
        if users:
            raise OpError("Раздел %s (%s) занят: %s. Закройте эти программы или выберите замену с перезагрузкой"
                          % (device, target, ", ".join(users)))
    done = []
    for target in targets:
        phase("Отключение %s" % target)
        result = run(["umount", target], timeout=120, check=False)
        if result.returncode != 0:
            for back in reversed(done):
                run(["mount", back], timeout=120, check=False)
            text = (result.stderr or result.stdout or "").strip().splitlines()
            raise OpError("Не удалось отключить %s: %s" % (target, text[-1] if text else "ошибка umount"))
        done.append(target)
    settle()
    return commands


def mount_of_device(path):
    for mount in mounts_of(parse_mountinfo(read_text("/proc/self/mountinfo")), path, node_majmin(path)):
        if not mount["ro"]:
            return mount["target"]
    return ""


def safe_label(value, limit, upper=False):
    text = re.sub(r"[^\w .@+-]", "", str(value or ""), flags=re.UNICODE)[:limit]
    return text.upper() if upper else text


def mkfs_command(device, fstype, label, size, swap=False):
    if swap:
        return ["mkswap"] + (["-L", safe_label(label, 15)] if label else []) + [device]
    if fstype in ("ext2", "ext3", "ext4"):
        return ["mkfs." + fstype, "-F", "-q"] + (["-L", safe_label(label, 16)] if label else []) + [device]
    if fstype == "xfs":
        return ["mkfs.xfs", "-f", "-q"] + (["-L", safe_label(label, 12)] if label else []) + [device]
    if fstype == "btrfs":
        return ["mkfs.btrfs", "-f", "-q"] + (["-L", safe_label(label, 255)] if label else []) + [device]
    if fstype == "vfat":
        bits = "32" if size >= 64 * MIB else "16"
        tool = "mkfs.fat" if which("mkfs.fat") and not which("mkfs.vfat") else "mkfs.vfat"
        return [tool, "-F", bits] + (["-n", safe_label(label, 11, True)] if label else []) + [device]
    raise OpError("Неподдерживаемая ФС: %s" % fstype)


def sfdisk_base(no_tell):
    command = ["sfdisk", "--no-reread"]
    if no_tell:
        command.append("--no-tell-kernel")
    return command


def parse_blkid(text, device):
    values = {}
    for line in text.splitlines():
        key, _, value = line.partition("=")
        values[key.strip()] = value.strip()
    return {"device": device, "uuid": values.get("UUID", ""), "partuuid": values.get("PARTUUID", "").lower(),
            "label": values.get("LABEL", ""), "fstype": values.get("TYPE", "")}


def blkid(device):
    result = run(["blkid", "-c", "/dev/null", "-o", "export", device], timeout=60, check=False)
    return parse_blkid(result.stdout, device)


def settle():
    if which("udevadm"):
        run(["udevadm", "settle", "--timeout=30"], timeout=60, check=False)


def wait_node(path, timeout=20):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            return True
        time.sleep(0.2)
    return os.path.exists(path)


def part_type(table, kind):
    types = GPT_TYPES if table == "gpt" else DOS_TYPES
    return types.get(kind, types["linux"])


def partition_line(table, sector, start, size, kind, name):
    """Строка sfdisk для нового раздела (start и size в байтах)."""
    line = "start=%d, size=%d, type=%s" % (start // sector, size // sector, part_type(table, kind))
    name = re.sub(r"[\"',\\]", "", str(name or ""))[:36]
    if table == "gpt" and name:
        line += ', name="%s"' % name
    return line


class DiskLock:
    """flock узла диска: systemd-udevd не трогает заблокированное устройство."""

    def __init__(self, disk):
        self.disk = disk
        self.fd = None

    def __enter__(self):
        import fcntl

        try:
            self.fd = os.open(self.disk, os.O_RDONLY)
            fcntl.flock(self.fd, fcntl.LOCK_EX)
        except OSError:
            self.fd = None
        return self

    def __exit__(self, *exc):
        if self.fd is not None:
            os.close(self.fd)


def sector_of(disk):
    table = sfdisk_table(disk)
    if table and table.get("sectorsize"):
        return table["sectorsize"], table
    name = posixpath.basename(disk)
    return as_int(read_text("/sys/class/block/%s/queue/logical_block_size" % name).strip(), 512) or 512, table


def check_region(disk, start, size):
    sector, table = sector_of(disk)
    total = as_int(read_text("/sys/class/block/%s/size" % posixpath.basename(disk)).strip()) * 512
    for region in free_regions(table, total, sector):
        if region["start"] <= start and start + size <= region["start"] + region["size"]:
            return sector, table
    raise OpError("Место %d МиБ с %d МиБ на %s уже занято" % (size // MIB, start // MIB, disk))


_TOOLS_CACHE = {}


def sfdisk_no_tell():
    if "no_tell" not in _TOOLS_CACHE:
        help_text = run(["sfdisk", "--help"], timeout=30, check=False).stdout if which("sfdisk") else ""
        _TOOLS_CACHE["no_tell"] = "--no-tell-kernel" in help_text
    return _TOOLS_CACHE["no_tell"]


def prepare(params):
    """Шаги разметки цели; ответ - новые разделы по ключам источника."""
    op = check_op(params.get("op"))
    steps = params.get("steps") or []
    dry = is_true(params.get("dry_run"))
    no_tell = sfdisk_no_tell()
    commands = []
    rows = {}
    created = []
    wiped = []
    try:
        for step in steps:
            kind = step.get("do")
            if kind == "newtable":
                disk = step["disk"]
                commands.append("sfdisk %s <<< 'label: gpt'" % disk)
                if not dry:
                    phase("Новая таблица GPT на %s" % disk)
                    if sfdisk_table(disk) is not None:
                        raise OpError("На %s уже есть таблица разделов" % disk)
                    with DiskLock(disk):
                        run(["sfdisk", "--quiet", disk], stdin="label: gpt\n", timeout=120)
                    settle()
            elif kind == "shrink_btrfs":
                commands += shrink_btrfs(step, no_tell, dry)
            elif kind in ("create", "replace"):
                device, cmds = make_partition(step, no_tell, dry, created, wiped)
                commands += cmds
                swap = is_true(step.get("swap"))
                mk = mkfs_command(device or "<новый раздел>", step.get("fstype") or "", step.get("label") or "",
                                  as_int(step.get("size")), swap)
                commands.append(" ".join(mk))
                if not dry:
                    phase("Файловая система на %s" % device)
                    run(mk, timeout=1800)
                    settle()
                    info = blkid(device)
                    info.update(created=kind == "create", disk=step.get("disk") or "",
                                number=next((n for d, n in created if partition_path(d, n) == device), 0))
                    rows[step["key"]] = info
            else:
                raise OpError("Неизвестный шаг разметки: %s" % kind)
    except Exception:
        if not dry:
            rollback(created, no_tell)
            if wiped:
                # Очищенный раздел больше не смонтируется: без nofail загрузка цели ждала бы его.
                mark_fstab_failed(op, wiped)
        raise
    return {"op": op, "rows": rows, "commands": commands, "dry_run": dry}


def make_partition(step, no_tell, dry, created, wiped):
    """Создать раздел в свободном месте или очистить заменяемый; путь устройства и команды."""
    commands = []
    if step["do"] == "replace":
        device = step["device"]
        live = step.get("unmount") or []
        if live:
            commands += unmount_live(device, live, dry)
        commands.append("wipefs -a %s" % device)
        # При проверке без изменений раздел ещё смонтирован: отключится на лету или после перезагрузки.
        if not ((live or is_true(step.get("after_reboot"))) and dry):
            reason = device_busy(device)
            if reason:
                raise OpError(reason)
        if dry:
            return device, commands
        phase("Очистка %s" % device)
        run(["wipefs", "-a", device], timeout=120)
        wiped.append({"device": device, "old_uuid": step.get("old_uuid") or ""})
        settle()
        return device, commands
    disk = step["disk"]
    start, size = as_int(step.get("start")), as_int(step.get("size"))
    kind = step.get("kind") or "linux"
    if dry:
        commands.append("sfdisk --append %s <<< 'start=%dMiB, size=%dMiB, %s'" % (disk, start // MIB, size // MIB, kind))
        return "", commands
    phase("Новый раздел на %s" % disk)
    with DiskLock(disk):
        sector, table = check_region(disk, start, size)
        label = table["label"] if table else "gpt"
        before = set(p["number"] for p in (table or {}).get("partitions") or [])
        line = partition_line(label, sector, start, size, kind, step.get("name"))
        commands.append("sfdisk --append %s <<< '%s'" % (disk, line))
        run(sfdisk_base(no_tell) + ["--quiet", "--append", disk], stdin=line + "\n", timeout=120)
        after = sfdisk_table(disk)
        numbers = sorted(set(p["number"] for p in (after or {}).get("partitions") or []) - before)
        if len(numbers) != 1:
            raise OpError("Не удалось найти новый раздел на %s" % disk)
        number = numbers[0]
        created.append((disk, number))
        run(["partx", "-a", "--nr", str(number), disk], timeout=60, check=False)
    settle()
    device = partition_path(disk, number)
    if not wait_node(device):
        raise OpError("Ядро не увидело новый раздел %s" % device)
    return device, commands


def rollback(created, no_tell):
    for disk, number in reversed(created):
        with DiskLock(disk):
            run(sfdisk_base(no_tell) + ["--quiet", "--delete", disk, str(number)], timeout=120, check=False)
            run(["partx", "-d", "--nr", str(number), disk], timeout=60, check=False)
    if created:
        settle()


def undo(params):
    """Убрать разделы неудавшейся операции: созданные удаляются, заменённые очищаются."""
    check_op(params.get("op"))
    no_tell = sfdisk_no_tell()
    done = []
    created = []
    for item in params.get("items") or []:
        device = item.get("device") or ""
        if not device or device_busy(device):
            continue
        run(["wipefs", "-a", device], timeout=120, check=False)
        if item.get("created") and item.get("disk") and as_int(item.get("number")):
            created.append((item["disk"], as_int(item["number"])))
        done.append(device)
    rollback(created, no_tell)
    return {"done": done}


def shrink_btrfs(step, no_tell, dry):
    """Уменьшить смонтированный btrfs и его раздел до step["size"] байт."""
    device, disk, number = step["device"], step["disk"], as_int(step.get("number"))
    new_size = as_int(step.get("size"))
    fs_size = new_size - 16 * MIB
    commands = ["btrfs filesystem resize <devid>:%d <точка монтирования>" % fs_size,
                "sfdisk -N %d %s <<< ', %dMiB'" % (number, disk, new_size // MIB),
                "partx -u --nr %d %s" % (number, disk),
                "btrfs filesystem resize <devid>:max <точка монтирования>"]
    mount = mount_of_device(device)
    if not mount:
        raise OpError("%s не смонтирован на запись: сжатие на лету невозможно" % device)
    if dry:
        return commands
    show = run(["btrfs", "filesystem", "show", mount], timeout=60).stdout
    devids = re.findall(r"^\s*devid\s+(\d+)", show, re.M)
    if len(devids) != 1:
        raise OpError("btrfs на нескольких устройствах")
    devid = devids[0]
    phase("Сжатие %s" % device)
    run(["btrfs", "filesystem", "resize", "%s:%d" % (devid, fs_size), mount], timeout=7200)
    with DiskLock(disk):
        sector, _table = sector_of(disk)
        run(sfdisk_base(no_tell) + ["--quiet", "-N", str(number), disk], stdin=", %d\n" % (new_size // sector),
            timeout=120)
        if run(["partx", "-u", "--nr", str(number), disk], timeout=60, check=False).returncode != 0:
            run(["resizepart", disk, str(number), str(new_size // 512)], timeout=60)
    settle()
    actual = as_int(read_text("/sys/class/block/%s/size" % posixpath.basename(device)).strip()) * 512
    if actual != new_size:
        raise OpError("Ядро не применило новый размер %s" % device)
    run(["btrfs", "filesystem", "resize", "%s:max" % devid, mount], timeout=600)
    return commands


# --- Передача ---------------------------------------------------------------------------------


def compressor(kind):
    if kind == "zstd":
        return ["zstd", "-T0", "-3", "-q", "-c"]
    if kind == "gzip":
        return ["pigz", "-1", "-c"] if which("pigz") else ["gzip", "-1", "-c"]
    return None


def decompressor(kind):
    if kind == "zstd":
        return ["zstd", "-d", "-q", "-c"]
    if kind == "gzip":
        return ["gzip", "-d", "-c"]
    return None


def escape_sed(text):
    return text.replace("\\", "\\\\").replace(",", "\\,").replace("&", "\\&")


def tar_create_command(directory, prefix, fstype, live_root, xattrs, acls):
    command = ["tar", "-c", "-f", "-", "--one-file-system", "--numeric-owner", "--sparse"]
    if fstype != "vfat":
        if xattrs:
            command += ["--xattrs", "--xattrs-include=*"]
        if acls:
            command.append("--acls")
    command.append("--anchored")
    for pattern in ALWAYS_EXCLUDES + (LIVE_EXCLUDES if live_root else ()):
        command.append("--exclude=" + pattern)
    if prefix:
        command.append("--transform=s,^\\./,%s/,S" % escape_sed(prefix))
    command += ["-C", directory, "."]
    return command


def tar_extract_command(directory, fstype, xattrs, acls):
    command = ["tar", "-x", "-i", "-f", "-", "--numeric-owner"]
    if fstype == "vfat":
        command += ["--no-same-owner", "--no-same-permissions"]
    else:
        command.append("-p")
        if xattrs:
            command += ["--xattrs", "--xattrs-include=*"]
        if acls:
            command.append("--acls")
    command += ["-C", directory]
    return command


class Pids:
    """Номера процессов операции для отмены из другой команды."""

    def __init__(self, directory, name):
        self.path = posixpath.join(directory, name + ".pids")
        self.items = [os.getpid()]
        self._save()

    def add(self, process):
        self.items.append(process.pid)
        self._save()

    def _save(self):
        try:
            with open(self.path, "w") as handle:
                handle.write(" ".join(str(pid) for pid in self.items))
        except OSError:
            pass

    def close(self):
        try:
            os.unlink(self.path)
        except OSError:
            pass


def install_signals():
    def stop(signum, _frame):
        raise SystemExit(128 + signum)

    for name in ("SIGTERM", "SIGHUP"):
        signal.signal(getattr(signal, name), stop)


def majmin_changed(device, expected):
    return bool(expected) and node_majmin(device) != expected


def mount_of_any(device):
    for mount in mounts_of(parse_mountinfo(read_text("/proc/self/mountinfo")), device, node_majmin(device)):
        if mount["root"] == "/":
            return mount["target"]
    return ""


class Source:
    """Каталоги источника для tar: (префикс, путь); монтирования и снимки убираются в close."""

    def __init__(self, params, directory):
        self.params = params
        self.directory = directory
        self.mounts = []
        self.snapshots = []
        self.snapdir = ""
        self.items = []
        self.state = posixpath.join(directory, "source.json")

    def _save(self):
        write_json(self.state, {"mounts": [m.path for m in self.mounts], "snapshots": self.snapshots,
                                "snapdir": self.snapdir})

    def open(self):
        p = self.params
        device, fstype, method = p["device"], p["fstype"], p.get("method") or ""
        if majmin_changed(device, p.get("majmin")):
            raise OpError("Устройство %s изменилось после анализа" % device)
        if fstype == "btrfs":
            options = "subvolid=5" + (",ro" if method in ("ro-mount", "mounted-ro") else "")
            top = TempMount(device, posixpath.join(self.directory, "src-top"), options)
            top.__enter__()
            self.mounts.append(top)
            self._save()
            subvols = [s for s in p.get("subvolumes") or [] if isinstance(s, str) and s and ".." not in s.split("/")]
            if method == "snapshot":
                self.snapdir = posixpath.join(top.path, ".dno-clone-" + check_op(p["op"]))
                os.makedirs(self.snapdir, 0o700, exist_ok=True)
                self._save()
                for index, path in enumerate([""] + subvols):
                    origin = posixpath.join(top.path, path) if path else top.path
                    if not os.path.isdir(origin):
                        continue
                    snap = posixpath.join(self.snapdir, str(index))
                    run(["btrfs", "subvolume", "snapshot", "-r", origin, snap], timeout=300)
                    self.snapshots.append(snap)
                    self._save()
                    self.items.append((path, snap))
            else:
                for path in [""] + subvols:
                    origin = posixpath.join(top.path, path) if path else top.path
                    if os.path.isdir(origin):
                        self.items.append((path, origin))
            return self
        if method == "ro-mount":
            mount = TempMount(device, posixpath.join(self.directory, "src"), ro_mount_options(fstype), fstype)
            mount.__enter__()
            self.mounts.append(mount)
            self._save()
            self.items.append(("", mount.path))
            return self
        target = p.get("mountpoint") or mount_of_any(device)
        if not target or not os.path.isdir(target):
            raise OpError("Раздел %s не смонтирован" % device)
        self.items.append(("", target))
        return self

    def close(self):
        for snap in reversed(self.snapshots):
            run(["btrfs", "subvolume", "delete", snap], timeout=300, check=False)
        if self.snapdir:
            try:
                os.rmdir(self.snapdir)
            except OSError:
                pass
        for mount in reversed(self.mounts):
            mount.close()
        try:
            os.unlink(self.state)
        except OSError:
            pass


def read_chunk(stream):
    return stream.read1(CHUNK) if hasattr(stream, "read1") else stream.read(CHUNK)


def produce(params, sink, pids):
    """tar каталогов источника -> (сжатие) -> sink(кусок); ход по байтам tar от занятого."""
    directory = op_dir(params["op"])
    total = as_int(params.get("used"))
    kind = params.get("compression") or "none"
    help_text = run(["tar", "--help"], timeout=30, check=False).stdout
    xattrs = "--xattrs" in help_text
    acls = "--acls" in help_text
    source = Source(params, directory)
    warnings = []
    try:
        phase("Подготовка источника")
        source.open()
        comp_cmd = compressor(kind)
        comp = None
        reader = None
        errors = []
        if comp_cmd:
            comp = subprocess.Popen(comp_cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            pids.add(comp)

            def pump():
                try:
                    while True:
                        data = read_chunk(comp.stdout)
                        if not data:
                            break
                        sink(data)
                except Exception as error:  # noqa: BLE001 - ошибка приёмника завершает передачу
                    errors.append(error)
                    comp.kill()

            reader = threading.Thread(target=pump, daemon=True)
            reader.start()
        done = 0
        last = 0.0
        phase("Передача")
        emit_progress(0, total)
        live_root = params.get("method") == "live" and (params.get("mountpoint") or "") == "/"
        for prefix, path in source.items:
            log = open(posixpath.join(directory, "tar.err"), "w+")
            command = tar_create_command(path, prefix, params["fstype"], live_root, xattrs, acls)
            tar = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=log)
            pids.add(tar)
            try:
                while True:
                    data = read_chunk(tar.stdout)
                    if not data:
                        break
                    done += len(data)
                    if errors:
                        raise errors[0]
                    if comp is not None:
                        comp.stdin.write(data)
                    else:
                        sink(data)
                    if time.time() - last > 0.5:
                        emit_progress(done, max(total, done))
                        last = time.time()
            except BaseException:
                tar.kill()
                raise
            code = tar.wait()
            log.seek(0)
            tail = [line.strip() for line in log.read().splitlines() if line.strip()][-3:]
            log.close()
            if code == 1 and params.get("method") == "live":
                warnings.append("Часть файлов менялась во время копирования")
            elif code != 0:
                raise OpError("tar: %s" % (" ".join(tail) or "код %d" % code))
        if comp is not None:
            comp.stdin.close()
            comp.wait()
            reader.join()
            if errors:
                raise errors[0]
            if comp.returncode != 0:
                raise OpError("Сжатие завершилось с кодом %d" % comp.returncode)
        emit_progress(done, max(total, done))
        return {"bytes": done, "warnings": warnings}
    finally:
        source.close()


def send(params):
    install_signals()
    pids = Pids(op_dir(params["op"]), "send")
    out = sys.stdout.buffer

    def sink(data):
        out.write(data)
        out.flush()

    try:
        result = produce(params, sink, pids)
        for text in result["warnings"]:
            phase("Предупреждение: " + text)
        return 0
    finally:
        pids.close()


# --- Приём ------------------------------------------------------------------------------------


def rewrite_fstab(text, mapping):
    """Спецификации разделов источника -> разделы цели; комментарии и столбцы сохраняются.

    mapping: {"uuid": {старый: новый}, "partuuid": {старый: новый}, "device": {путь: "UUID=новый"}}.
    Ответ: (текст, предупреждения о строках, которые ведут на разделы, которых нет на цели)."""
    uuids = {k.lower(): v for k, v in (mapping.get("uuid") or {}).items()}
    partuuids = {k.lower(): v for k, v in (mapping.get("partuuid") or {}).items()}
    devices = dict(mapping.get("device") or {})
    out = []
    warnings = []
    for line in text.splitlines(True):
        match = re.match(r"^(\s*)(\S+)(\s+)(\S+)(.*)$", line, re.S)
        if not match or match.group(2).startswith("#"):
            out.append(line)
            continue
        spec = match.group(2)
        new = None
        known = True
        key, _, value = spec.partition("=")
        if key == "UUID" and value:
            new = "UUID=" + uuids[value.lower()] if value.lower() in uuids else None
            known = new is not None
        elif key == "PARTUUID" and value:
            new = "PARTUUID=" + partuuids[value.lower()] if value.lower() in partuuids else None
            known = new is not None
        elif spec.startswith("/dev/disk/by-uuid/"):
            value = spec.rsplit("/", 1)[1].lower()
            new = "/dev/disk/by-uuid/" + uuids[value] if value in uuids else None
            known = new is not None
        elif spec.startswith("/dev/disk/by-partuuid/"):
            value = spec.rsplit("/", 1)[1].lower()
            new = "/dev/disk/by-partuuid/" + partuuids[value] if value in partuuids else None
            known = new is not None
        elif re.match(r"^/dev/(sd|vd|hd|xvd|nvme|mmcblk)", spec):
            new = devices.get(spec)
            known = new is not None
        if new:
            out.append(match.group(1) + new + match.group(3) + match.group(4) + match.group(5))
            continue
        if not known:
            warnings.append("fstab копии: %s (%s) - раздела нет на цели" % (spec, _unescape(match.group(4))))
        out.append(line)
    return "".join(out), warnings


def fix_copied_fstab(root, subvols, mapping):
    warnings = []
    for base in [root] + [posixpath.join(root, s) for s in subvols or []]:
        path = posixpath.join(base, "etc", "fstab")
        if not os.path.isfile(path) or os.path.islink(path):
            continue
        with open(path, encoding="utf-8", errors="surrogateescape") as handle:
            text = handle.read()
        new, found = rewrite_fstab(text, mapping)
        warnings += found
        if new != text:
            with open(path, "w", encoding="utf-8", errors="surrogateescape") as handle:
                handle.write(new)
    return warnings


def receive_into(params, stdin_fd=0):
    """Принять поток tar в раздел params["device"] (ФС уже создана)."""
    op = check_op(params.get("op"))
    directory = op_dir(op)
    device, fstype = params["device"], params["fstype"]
    reason = device_busy(device)
    if reason:
        raise OpError(reason)
    safe = re.sub(r"[^0-9A-Za-z]", "_", device)
    pids = Pids(directory, "receive-" + safe)
    dst = TempMount(device, posixpath.join(directory, "dst-" + safe), "rw", fstype)
    ok = False
    total = 0
    tar = dec = None
    try:
        dst.__enter__()
        subvols = [s for s in params.get("subvolumes") or [] if isinstance(s, str) and s and ".." not in s.split("/")]
        if fstype == "btrfs":
            for path in sorted(subvols, key=lambda s: (s.count("/"), s)):
                target = posixpath.join(dst.path, path)
                os.makedirs(posixpath.dirname(target), exist_ok=True)
                run(["btrfs", "subvolume", "create", target], timeout=120)
        help_text = run(["tar", "--help"], timeout=30, check=False).stdout
        command = tar_extract_command(dst.path, fstype, "--xattrs" in help_text, "--acls" in help_text)
        log = open(posixpath.join(directory, "untar-%s.err" % safe), "w+")
        dec_cmd = decompressor(params.get("compression") or "none")
        if dec_cmd:
            dec = subprocess.Popen(dec_cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            pids.add(dec)
            tar = subprocess.Popen(command, stdin=dec.stdout, stderr=log)
            dec.stdout.close()
            feed = dec.stdin
        else:
            tar = subprocess.Popen(command, stdin=subprocess.PIPE, stderr=log)
            feed = tar.stdin
        pids.add(tar)
        while True:
            data = os.read(stdin_fd, CHUNK)
            if not data:
                break
            total += len(data)
            feed.write(data)
        feed.close()
        if dec is not None and dec.wait() != 0:
            raise OpError("Распаковка сжатого потока завершилась с кодом %d" % dec.returncode)
        code = tar.wait()
        log.seek(0)
        tail = [line.strip() for line in log.read().splitlines() if line.strip()][-3:]
        log.close()
        if code != 0:
            raise OpError("tar: %s" % (" ".join(tail) or "код %d" % code))
        if total == 0:
            raise OpError("Поток данных пуст: источник ничего не передал")
        warnings = []
        default = params.get("default_subvol") or ""
        if fstype == "btrfs" and default and default in subvols:
            run(["btrfs", "subvolume", "set-default", posixpath.join(dst.path, default)], timeout=60)
        warnings += fix_copied_fstab(dst.path, subvols if fstype == "btrfs" else [], params.get("fstab_map") or {})
        run(["sync"], timeout=600, check=False)
        ok = True
        return {"key": params.get("key"), "device": device, "bytes": total, "warnings": warnings}
    finally:
        for proc in (tar, dec):
            if proc is not None and proc.poll() is None:
                proc.kill()
        dst.close()
        pids.close()
        if not ok and not device_busy(device):
            # Недописанная ФС не должна остаться пригодной к монтированию.
            run(["wipefs", "-a", device], timeout=120, check=False)


def receive(params):
    install_signals()
    return reply(receive_into(params))


# --- fstab цели -----------------------------------------------------------------------------


def fstab_options(fstype):
    if fstype == "vfat":
        return "umask=0077,nofail", "0 2"
    if fstype in ("btrfs", "xfs"):
        return "defaults,nofail", "0 0"
    return "defaults,nofail", "0 2"


def update_target_fstab(text, replace, append, swaps):
    """Правка fstab цели: замены разделов, новые точки монтирования, swap. Ответ: (текст, предупреждения)."""
    warnings = []
    lines = text.splitlines(True)
    if lines and not lines[-1].endswith("\n"):
        lines[-1] += "\n"
    mounts = set(entry["file"] for entry in parse_fstab(text))
    for item in replace or []:
        olds = set()
        if item.get("old_uuid"):
            olds |= {"UUID=" + item["old_uuid"].lower(), "/dev/disk/by-uuid/" + item["old_uuid"].lower()}
        if item.get("device"):
            olds.add(item["device"])
        for index, line in enumerate(lines):
            match = re.match(r"^(\s*)(\S+)(\s+)(\S+)(\s+)(\S+)(.*)$", line, re.S)
            if not match or match.group(2).startswith("#"):
                continue
            spec = match.group(2)
            norm = spec
            if spec[:5].upper() == "UUID=":
                norm = "UUID=" + spec[5:].lower()
            elif spec.startswith("/dev/disk/by-uuid/"):
                norm = spec.lower()
            if norm in olds:
                fstype = item.get("fstype") or match.group(6)
                lines[index] = "%s%s%s%s%s%s%s" % (match.group(1), "UUID=" + item["uuid"], match.group(3),
                                                   match.group(4), match.group(5), fstype, match.group(7))
    for item in append or []:
        mount = item.get("mount") or ""
        if not mount.startswith("/") or re.search(r"\s", mount):
            continue
        if mount in mounts:
            warnings.append("Точка %s уже есть в fstab цели: строка не добавлена" % mount)
            continue
        options, tail = fstab_options(item.get("fstype"))
        lines.append("UUID=%s %s %s %s %s\n" % (item["uuid"], mount, item.get("fstype"), options, tail))
        mounts.add(mount)
    for item in swaps or []:
        lines.append("UUID=%s none swap defaults,nofail 0 0\n" % item["uuid"])
    return "".join(lines), warnings


def write_authorized(lines):
    os.makedirs("/root/.ssh", 0o700, exist_ok=True)
    mode = 0o600
    try:
        mode = os.stat(AUTHORIZED).st_mode & 0o777
    except OSError:
        pass
    tmp = AUTHORIZED + ".dno-clone.tmp"
    with open(tmp, "w", encoding="utf-8") as handle:
        handle.write("".join(lines))
    os.chmod(tmp, mode)
    os.replace(tmp, AUTHORIZED)
    if which("restorecon"):
        run(["restorecon", AUTHORIZED], timeout=30, check=False)


def verify_fstab(path):
    if not which("findmnt"):
        return True, ""
    result = run(["findmnt", "--verify", "--tab-file", path], timeout=60, check=False)
    text = (result.stderr or "") + (result.stdout or "")
    if "unrecognized option" in text.lower() or "unknown option" in text.lower():
        return True, ""
    lines = text.strip().splitlines()
    return result.returncode == 0, lines[-1] if lines else ""


def fstab_norm(spec):
    if spec[:5].upper() == "UUID=":
        return "UUID=" + spec[5:].lower()
    if spec.startswith("/dev/disk/by-uuid/"):
        return spec.lower()
    return spec


def fstab_olds(old_uuid, device):
    """Источники строки fstab, которые означают этот раздел."""
    olds = set()
    if old_uuid:
        olds |= {"UUID=" + old_uuid.lower(), "/dev/disk/by-uuid/" + old_uuid.lower()}
    if device:
        olds.add(device)
    return olds


FSTAB_LINE = re.compile(r"^(\s*)(\S+)(\s+)(\S+)(\s+)(\S+)(\s+)(\S+)(.*)$", re.S)


def edit_fstab_options(text, olds, change):
    """Параметры строк fstab с источником из olds; ответ: (текст, сколько строк подошло)."""
    lines = text.splitlines(True)
    count = 0
    for index, line in enumerate(lines):
        match = FSTAB_LINE.match(line)
        if not match or match.group(2).startswith("#") or fstab_norm(match.group(2)) not in olds:
            continue
        count += 1
        options = change(match.group(8))
        if options != match.group(8):
            lines[index] = "".join(match.group(1, 2, 3, 4, 5, 6, 7)) + options + match.group(9)
    return "".join(lines), count


def hide_options(options, op):
    tag = HIDE_TAG + op
    return options if tag in options.split(",") else options + ",noauto," + tag


def unhide_fstab(text, op):
    return text.replace(",noauto," + HIDE_TAG + op, "")


def nofail_options(options):
    return options if "nofail" in options.split(",") else options + ",nofail"


def save_fstab(op, original, text):
    """Записать fstab цели (прежний - копией /etc/fstab.dno-clone-<op>); не прошёл проверку - вернуть прежний."""
    path = "/etc/fstab"
    backup = "/etc/fstab.dno-clone-%s" % op
    if not os.path.exists(backup):
        with open(backup, "w", encoding="utf-8") as handle:
            handle.write(original)
    before_ok = verify_fstab(backup)[0]
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(text)
    ok, message = verify_fstab(path)
    if before_ok and not ok:
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(original)
        raise OpError("Новый fstab не прошёл проверку, прежний восстановлен: %s" % message)
    run(["systemctl", "daemon-reload"], timeout=60, check=False)


def mark_fstab_failed(op, wiped):
    """Строки fstab очищенных разделов получают nofail."""
    original = read_text("/etc/fstab")
    text = original
    for item in wiped:
        text = edit_fstab_options(text, fstab_olds(item.get("old_uuid"), item.get("device")), nofail_options)[0]
    if text != original:
        try:
            save_fstab(op, original, text)
        except (OSError, OpError):
            pass


def mounted_targets():
    return set(m["target"] for m in parse_mountinfo(read_text("/proc/self/mountinfo")))


def mount_points(points, warnings):
    """Подключить точки fstab, которые ещё не подключены."""
    mounted = mounted_targets()
    for point in points or []:
        if not isinstance(point, str) or not point.startswith("/") or point in mounted:
            continue
        try:
            os.makedirs(point, 0o755, exist_ok=True)
        except OSError:
            pass
        result = run(["mount", point], timeout=300, check=False)
        if result.returncode != 0:
            text = (result.stderr or result.stdout or "").strip().splitlines()
            warnings.append("Не удалось подключить %s: %s" % (point, text[-1] if text else "ошибка mount"))
        else:
            mounted.add(point)


def finalize(params):
    op = check_op(params.get("op"))
    original = read_text("/etc/fstab")
    text, warnings = update_target_fstab(original, params.get("replace"), params.get("append"), params.get("swaps"))
    for item in params.get("failed") or []:
        text, count = edit_fstab_options(text, fstab_olds(item.get("old_uuid"), item.get("device")), nofail_options)
        if count:
            warnings.append("%s очищен после сбоя: его строки в fstab цели получили nofail" % item.get("device"))
    if is_true(params.get("unhide")):
        text = unhide_fstab(text, op)
    if text != original:
        for item in params.get("append") or []:
            mount = item.get("mount") or ""
            if mount.startswith("/"):
                os.makedirs(mount, 0o755, exist_ok=True)
        save_fstab(op, original, text)
    if is_true(params.get("unhide")):
        remove_guard(op)
    for item in params.get("swaps") or []:
        run(["swapon", "UUID=" + item["uuid"]], timeout=60, check=False)
    mount_points(params.get("mount"), warnings)
    if is_true(params.get("unlease", True)):
        unlease(op)
    return {"op": op, "warnings": warnings, "changed": text != original}


# --- Перезагрузка цели (сжатие ext, отключение точек на одну загрузку) ------------------------

HOOK_SCRIPT = r'''# dno-clone: сжатие ext до монтирования корня (хук pre-mount временного initramfs).
dno_clone_shrink() {
    jobs=/etc/dno-clone.jobs
    [ -f "$jobs" ] || return 0
    op=$(sed -n 's/^op //p' "$jobs")
    [ -n "$op" ] || return 0
    status=/run/initramfs/dno-clone-$op.status
    [ -f "$status" ] && return 0
    mkdir -p /run/initramfs
    : > "$status.part"
    grep '^shrink ' "$jobs" | while read -r _kind uuid size; do
        dev=$(blkid -U "$uuid" 2>/dev/null)
        if [ -z "$dev" ]; then echo "error $uuid нет устройства с этим UUID" >> "$status.part"; continue; fi
        name=$(basename "$(readlink -f "$dev")")
        num=$(cat "/sys/class/block/$name/partition" 2>/dev/null)
        if [ -z "$num" ]; then echo "error $uuid $dev не раздел" >> "$status.part"; continue; fi
        disk=/dev/$(basename "$(readlink -f "/sys/class/block/$name/..")")
        cur=$(( $(cat "/sys/class/block/$name/size") * 512 ))
        if [ "$cur" -le "$size" ]; then echo "ok $uuid $cur" >> "$status.part"; continue; fi
        fs_k=$(( (size - 16777216) / 1024 ))
        part_m=$(( size / 1048576 ))
        e2fsck -f -y "$dev" > /run/initramfs/dno-clone-fsck.log 2>&1
        rc=$?
        if [ "$rc" -ge 4 ]; then echo "error $uuid e2fsck: код $rc" >> "$status.part"; continue; fi
        if ! resize2fs "$dev" "${fs_k}K" > /run/initramfs/dno-clone-resize.log 2>&1; then
            echo "error $uuid resize2fs: $(grep . /run/initramfs/dno-clone-resize.log | tail -n 1)" >> "$status.part"
            continue
        fi
        if ! echo ", ${part_m}MiB" | sfdisk --no-reread -N "$num" "$disk" > /run/initramfs/dno-clone-sfdisk.log 2>&1; then
            resize2fs "$dev" > /dev/null 2>&1
            echo "error $uuid sfdisk: $(grep . /run/initramfs/dno-clone-sfdisk.log | tail -n 1)" >> "$status.part"
            continue
        fi
        partx -u --nr "$num" "$disk" > /dev/null 2>&1
        udevadm settle > /dev/null 2>&1
        resize2fs "$dev" > /dev/null 2>&1
        cur=$(( $(cat "/sys/class/block/$name/size") * 512 ))
        echo "ok $uuid $cur" >> "$status.part"
    done
    mv "$status.part" "$status"
}
dno_clone_shrink
'''


def boot_id():
    return read_text("/proc/sys/kernel/random/boot_id").strip()


def boot_kernels():
    """Ядра с образом initramfs в /boot: [{kver, initrd, size}]."""
    found = []
    try:
        versions = sorted(os.listdir("/lib/modules"))
    except OSError:
        versions = []
    for kver in versions:
        for pattern in INITRD_NAMES:
            path = pattern.format(k=kver)
            if os.path.isfile(path) and not os.path.islink(path):
                found.append({"kver": kver, "initrd": path, "size": os.path.getsize(path)})
                break
    return found


def offline_support():
    """Можно ли сжать ext при перезагрузке: инструменты, образы initramfs и место в /boot."""
    missing = [name for name in OFFLINE_TOOLS if not which(name)]
    kernels = boot_kernels()
    reason = ""
    if missing:
        reason = "На цели нет " + ", ".join(missing)
    elif not kernels:
        reason = "В /boot нет образа initramfs"
    else:
        need = sum(k["size"] for k in kernels) + max(k["size"] for k in kernels) * 2 + 32 * MIB
        try:
            free = shutil.disk_usage("/boot").free
        except OSError:
            free = 0
        if free < need:
            reason = "В /boot мало места для временного initramfs: нужно %d МиБ" % (need // MIB)
    return {"ok": not reason, "reason": reason, "kernels": [k["kver"] for k in kernels]}


def guard_paths(op):
    name = "dno-clone-guard-" + check_op(op)
    return (name, posixpath.join(GUARD_DIR, "guard-%s.sh" % op), posixpath.join(UNIT_DIR, name + ".service"),
            posixpath.join(UNIT_DIR, name + ".timer"))


def guard_script(op):
    name, script, service, timer = guard_paths(op)
    suffix = ".dno-clone-" + op
    lines = [
        "#!/bin/sh",
        "# Возврат загрузки и fstab, если операция клонирования %s не закончилась." % op,
        'for f in /boot/*%s; do [ -f "$f" ] && mv -f "$f" "${f%%%s}"; done' % (suffix, suffix),
        "sed -i 's/,noauto,%s%s//g' /etc/fstab" % (HIDE_TAG, op),
        "systemctl disable %s.timer" % name,
        "rm -f %s %s %s" % (service, timer, script),
        "systemctl daemon-reload",
    ]
    return "\n".join(lines) + "\n"


def install_guard(op):
    """Таймер на цели: через GUARD_DELAY после загрузки вернуть прежние initramfs и fstab, если операция
    не закончилась (ядро не вернулось). Работает только с файлами в /etc и /boot."""
    name, script, service, timer = guard_paths(op)
    os.makedirs(GUARD_DIR, 0o755, exist_ok=True)
    with open(script, "w", encoding="utf-8") as handle:
        handle.write(guard_script(op))
    os.chmod(script, 0o755)
    with open(service, "w", encoding="utf-8") as handle:
        handle.write("[Unit]\nDescription=dno-tool: clone %s guard\n\n[Service]\nType=oneshot\nExecStart=/bin/sh %s\n"
                     % (op, script))
    with open(timer, "w", encoding="utf-8") as handle:
        handle.write("[Unit]\nDescription=dno-tool: clone %s guard\n\n[Timer]\nOnBootSec=%s\n\n[Install]\n"
                     "WantedBy=timers.target\n" % (op, GUARD_DELAY))
    run(["systemctl", "daemon-reload"], timeout=60, check=False)
    run(["systemctl", "enable", name + ".timer"], timeout=60)


def remove_guard(op):
    name, script, service, timer = guard_paths(op)
    if not any(os.path.exists(path) for path in (script, service, timer)):
        return
    run(["systemctl", "disable", name + ".timer"], timeout=60, check=False)
    for path in (service, timer, script):
        try:
            os.unlink(path)
        except OSError:
            pass
    run(["systemctl", "daemon-reload"], timeout=60, check=False)


def restore_initrds(op):
    """Прежние образы initramfs на место."""
    suffix = ".dno-clone-" + check_op(op)
    restored = []
    try:
        names = os.listdir("/boot")
    except OSError:
        return restored
    for name in names:
        if name.endswith(suffix):
            path = "/boot/" + name
            os.replace(path, path[:-len(suffix)])
            restored.append(path[:-len(suffix)])
    return restored


def offline_prepare(params):
    """Подготовка перезагрузки цели; ответ - номер загрузки до неё и команды."""
    op = check_op(params.get("op"))
    dry = is_true(params.get("dry_run"))
    shrink = params.get("shrink") or []
    hide = params.get("hide") or []
    commands = []
    kernels = []
    if shrink:
        support = offline_support()
        if not support["ok"]:
            raise OpError(support["reason"])
        kernels = boot_kernels()
        for item in shrink:
            device = item.get("device") or ""
            info = blkid(device)
            if not info["uuid"] or info["uuid"].lower() != str(item.get("uuid") or "").lower():
                raise OpError("UUID раздела %s изменился: повторите анализ" % device)
            if info["fstype"] not in ("ext2", "ext3", "ext4"):
                raise OpError("%s - не ext2/3/4: сжатие при загрузке невозможно" % device)
            commands.append("при загрузке: e2fsck -f -y %s; resize2fs %s; sfdisk -N <номер> (%d МиБ)"
                            % (device, device, as_int(item.get("size")) // MIB))
        for kernel in kernels:
            commands.append("dracut -f --kver %s ... %s (прежний образ - %s.dno-clone-%s)"
                            % (kernel["kver"], kernel["initrd"], kernel["initrd"], op))
    original = read_text("/etc/fstab")
    text = original
    for item in hide:
        device = item.get("device") or ""
        mounts = [m for m in item.get("mounts") or [] if isinstance(m, str)]
        for mount in mounts:
            if mount_blocked(mount, REBOOT_BLOCKED):
                raise OpError("%s нужен для загрузки системы: его нельзя отключить" % mount)
        text, count = edit_fstab_options(text, fstab_olds(item.get("old_uuid"), device), lambda o: hide_options(o, op))
        if not count:
            raise OpError("Для %s нет строки в /etc/fstab: отключить его на время загрузки нельзя" % device)
        commands.append("fstab: %s не подключается при следующей загрузке (noauto)" % (", ".join(mounts) or device))
    if dry:
        return {"op": op, "commands": commands, "dry_run": True}
    directory = op_dir(op)
    install_guard(op)
    try:
        if shrink:
            hook = posixpath.join(directory, "hook.sh")
            jobs = posixpath.join(directory, "jobs")
            with open(hook, "w", encoding="utf-8") as handle:
                handle.write(HOOK_SCRIPT)
            with open(jobs, "w", encoding="utf-8") as handle:
                handle.write("op %s\n" % op)
                for item in shrink:
                    handle.write("shrink %s %d\n" % (str(item["uuid"]).lower(), as_int(item.get("size"))))
            for kernel in kernels:
                backup = kernel["initrd"] + ".dno-clone-" + op
                if not os.path.exists(backup):
                    shutil.copy2(kernel["initrd"], backup)
                phase("Временный initramfs %s" % kernel["kver"])
                result = run(["dracut", "-f", "--kver", kernel["kver"], "--include", hook, HOOK_TARGET,
                              "--include", jobs, JOBS_TARGET, "--install", INITRD_INSTALL, kernel["initrd"]],
                             timeout=1800, check=False)
                if result.returncode != 0:
                    tail = (result.stderr or result.stdout or "").strip().splitlines()
                    raise OpError("dracut %s: %s" % (kernel["kver"], tail[-1] if tail else "код %d" % result.returncode))
        if text != original:
            save_fstab(op, original, text)
    except Exception:
        offline_abort({"op": op})
        raise
    return {"op": op, "boot_id": boot_id(), "commands": commands, "dry_run": False,
            "kernels": [k["kver"] for k in kernels]}


def offline_restore(params):
    """После перезагрузки: прежние образы initramfs на место и итоги хука; до неё ничего не меняет."""
    op = check_op(params.get("op"))
    current = boot_id()
    if params.get("boot_id") and current == params.get("boot_id"):
        return {"op": op, "rebooted": False, "boot_id": current}
    restored = restore_initrds(op)
    path = "/run/initramfs/dno-clone-%s.status" % op
    results = []
    for line in read_text(path).splitlines():
        bits = line.strip().split(" ", 2)
        if len(bits) >= 2:
            results.append({"ok": bits[0] == "ok", "uuid": bits[1], "text": bits[2] if len(bits) > 2 else ""})
    return {"op": op, "rebooted": True, "boot_id": current, "hook": os.path.exists(path), "results": results,
            "restored": restored}


def offline_abort(params):
    """Вернуть всё, что сделала подготовка перезагрузки: образы initramfs, fstab, таймер; подключить точки."""
    op = check_op(params.get("op"))
    warnings = []
    restore_initrds(op)
    original = read_text("/etc/fstab")
    text = unhide_fstab(original, op)
    if text != original:
        save_fstab(op, original, text)
    remove_guard(op)
    mount_points(params.get("mount"), warnings)
    return {"op": op, "warnings": warnings}


def reboot_host():
    """Перезагрузка через 3 с: ответ успевает уйти ядру."""
    systemctl = which("systemctl")
    if systemctl and which("systemd-run"):
        result = run(["systemd-run", "--quiet", "--on-active=3", "--unit", "dno-clone-reboot-%d" % int(time.time()),
                      systemctl, "reboot"], timeout=60, check=False)
        if result.returncode == 0:
            return {"scheduled": True}
    subprocess.Popen(["/bin/sh", "-c", "sleep 3; systemctl reboot || reboot"], stdin=subprocess.DEVNULL,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    return {"scheduled": True}


# --- Прямая передача -------------------------------------------------------------------------


def authorized_line(public, op, sources, expiry=""):
    options = ["restrict"]
    if sources:
        options.append('from="%s"' % ",".join(sources))
    if expiry:
        options.append('expiry-time="%s"' % expiry)
    options.append('command="python3 -I %s direct-entry %s"' % (INSTALLED, op))
    return "%s %s %s%s\n" % (",".join(options), public.strip(), KEY_TAG, op)


def authorize_add(params):
    op = check_op(params.get("op"))
    directory = op_dir(op)
    jobs = params.get("jobs") or {}
    if not isinstance(jobs, dict) or any(not JOB_RE.match(str(job)) for job in jobs):
        raise OpError("Неверные задания приёма")
    write_json(posixpath.join(directory, "jobs.json"), {"op": op, "jobs": jobs})
    line = authorized_line(params["public"], op, params.get("sources") or [], params.get("expiry") or "")
    try:
        with open(AUTHORIZED, encoding="utf-8") as handle:
            lines = handle.read().splitlines(True)
    except OSError:
        lines = []
    if lines and not lines[-1].endswith("\n"):
        lines[-1] += "\n"
    lines = [l for l in lines if not l.rstrip().endswith(KEY_TAG + op)] + [line]
    write_authorized(lines)
    ttl = max(300, min(as_int(params.get("ttl"), 10800), 86400))
    if which("systemd-run"):
        run(["systemd-run", "--quiet", "--collect", "--unit", "dno-clone-unauth-%s" % op,
             "--on-active=%ds" % ttl, "python3", "-I", INSTALLED, "authorize-remove", op], timeout=60, check=False)
    return {"op": op}


def authorize_remove(op):
    check_op(op)
    try:
        with open(AUTHORIZED, encoding="utf-8") as handle:
            lines = handle.read().splitlines(True)
    except OSError:
        lines = None
    if lines is not None:
        keep = [l for l in lines if not l.rstrip().endswith(KEY_TAG + op)]
        if keep != lines:
            write_authorized(keep)
    if which("systemctl"):
        for suffix in (".timer", ".service"):
            run(["systemctl", "stop", "dno-clone-unauth-%s%s" % (op, suffix)], timeout=30, check=False)
    try:
        os.unlink(posixpath.join(RUN_DIR, op, "jobs.json"))
    except OSError:
        pass
    return {"op": op}


def entry_command(original):
    """Разбор SSH_ORIGINAL_COMMAND ключа операции: ("probe",), ("receive", задание) или None."""
    command = (original or "").split()
    if command == ["probe"]:
        return ("probe",)
    if len(command) == 2 and command[0] == "receive" and JOB_RE.match(command[1]):
        return ("receive", command[1])
    return None


def direct_entry(op):
    """Принудительная команда ключа операции: только проверка и приём по заданию из jobs.json."""
    check_op(op)
    command = entry_command(os.environ.get("SSH_ORIGINAL_COMMAND", ""))
    if command == ("probe",):
        sys.stdout.write("dno-clone-ok\n")
        sys.stdout.flush()
        return 0
    if command and command[0] == "receive":
        install_signals()
        jobs = (read_json(posixpath.join(RUN_DIR, op, "jobs.json")) or {}).get("jobs") or {}
        params = jobs.get(command[1])
        if not isinstance(params, dict):
            return reply({"error": "Нет задания приёма %s" % command[1]}, 1)
        return reply(receive_into(dict(params, op=op)))
    return reply({"error": "Команда не разрешена"}, 1)


class Receiver:
    """Цель прямой передачи: процесс ssh, очередь кусков, итог."""

    def __init__(self, item, key, known):
        import queue

        self.job = item["job"]
        self.host = item["host"]
        self.port = as_int(item.get("port"), 22)
        self.alias = item.get("alias") or self.job
        self.base = ["ssh", "-i", key, "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes",
                     "-o", "StrictHostKeyChecking=yes", "-o", "UserKnownHostsFile=" + known,
                     "-o", "GlobalKnownHostsFile=/dev/null", "-o", "HostKeyAlias=" + self.alias,
                     "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=15", "-o", "ServerAliveCountMax=8",
                     "-p", str(self.port), "root@" + self.host]
        self.queue = queue.Queue(maxsize=32)
        self.proc = None
        self.error = ""
        self.out = b""
        self.err = b""
        self.alive = True
        self.thread = None
        self.readers = []

    def probe(self):
        result = run(self.base + ["probe"], timeout=30, check=False)
        if "dno-clone-ok" not in (result.stdout or ""):
            tail = (result.stderr or result.stdout or "").strip().splitlines()[-1:]
            self.error = "Источник не подключился к цели: %s" % (tail[0] if tail else "код %d" % result.returncode)
            self.alive = False
        return self.alive

    def start(self):
        self.proc = subprocess.Popen(self.base + ["receive", self.job], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        def collect(stream, name):
            setattr(self, name, stream.read())

        for stream, name in ((self.proc.stdout, "out"), (self.proc.stderr, "err")):
            thread = threading.Thread(target=collect, args=(stream, name), daemon=True)
            thread.start()
            self.readers.append(thread)
        self.thread = threading.Thread(target=self._write, daemon=True)
        self.thread.start()

    def _write(self):
        while True:
            data = self.queue.get()
            if data is None:
                break
            try:
                self.proc.stdin.write(data)
            except (OSError, ValueError):
                self.alive = False
                self.error = self.error or "Цель закрыла соединение"
                break
        try:
            self.proc.stdin.close()
        except (OSError, ValueError):
            pass

    def put(self, data, stall):
        import queue

        deadline = time.time() + stall
        while self.alive:
            try:
                self.queue.put(data, timeout=1.0)
                return
            except queue.Full:
                if time.time() > deadline:
                    self.drop("Цель перестала принимать данные")

    def drop(self, error):
        self.alive = False
        self.error = self.error or error
        if self.proc is not None and self.proc.poll() is None:
            self.proc.kill()

    def finish(self):
        if self.proc is None:
            return {"ok": False, "error": self.error or "Не запущено"}
        if self.alive:
            self.queue.put(None)
        self.thread.join(7200)
        code = self.proc.wait()
        for thread in self.readers:
            thread.join(10)
        result = None
        for line in reversed(self.out.decode("utf-8", "replace").splitlines()):
            if line.startswith(MARK):
                try:
                    result = json.loads(line[len(MARK):])
                except ValueError:
                    result = None
                break
        if isinstance(result, dict) and result.get("error"):
            return {"ok": False, "error": str(result["error"])}
        if code == 0 and isinstance(result, dict) and self.alive:
            return {"ok": True, "reply": result}
        tail = self.err.decode("utf-8", "replace").strip().splitlines()[-1:]
        return {"ok": False, "error": self.error or (tail[0] if tail else "Код %d" % code)}


def send_direct(params):
    install_signals()
    op = check_op(params["op"])
    directory = op_dir(op)
    key_data = sys.stdin.buffer.read()
    key = posixpath.join(directory, "key")
    known = posixpath.join(directory, "known_hosts")
    pids = Pids(directory, "send")
    results = {}
    try:
        fd = os.open(key, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "wb") as handle:
            handle.write(key_data)
        with open(known, "w", encoding="utf-8") as handle:
            for item in params.get("targets") or []:
                handle.write("%s %s\n" % (item.get("alias") or item["job"], item["host_key"].strip()))
        receivers = [Receiver(item, key, known) for item in params.get("targets") or []]
        phase("Проверка связи источника с целями")
        for receiver in receivers:
            if not receiver.probe():
                emit(TARGET_MARK, "%s|failed|%s" % (receiver.job, receiver.error))
        active = [r for r in receivers if r.alive]
        for receiver in active:
            receiver.start()
            pids.add(receiver.proc)
            emit(TARGET_MARK, "%s|transferring|" % receiver.job)
        stall = as_int(params.get("stall"), 120)

        def sink(data):
            live = [r for r in active if r.alive]
            if not live:
                raise OpError("Ни одна цель не принимает данные")
            for receiver in live:
                receiver.put(data, stall)

        source_error = ""
        if active:
            try:
                produce(params, sink, pids)
            except (OpError, OSError) as error:
                source_error = str(error)
                for receiver in active:
                    receiver.drop("Ошибка источника: %s" % source_error)
        for receiver in receivers:
            result = receiver.finish() if receiver in active else {"ok": False, "error": receiver.error}
            results[receiver.job] = result
            emit(TARGET_MARK, "%s|%s|%s" % (receiver.job, "done" if result["ok"] else "failed",
                                            result.get("error", "")))
        return reply({"targets": results, "source_error": source_error})
    finally:
        for path in (key, known):
            try:
                os.unlink(path)
            except OSError:
                pass
        pids.close()


# --- Отмена и уборка --------------------------------------------------------------------------


def cancel(op):
    check_op(op)
    directory = posixpath.join(RUN_DIR, op)
    killed = []
    if os.path.isdir(directory):
        for name in os.listdir(directory):
            if not name.endswith(".pids"):
                continue
            for pid in read_text(posixpath.join(directory, name)).split():
                if pid.isdigit() and int(pid) != os.getpid():
                    try:
                        os.kill(int(pid), signal.SIGTERM)
                        killed.append(int(pid))
                    except OSError:
                        pass
        if killed:
            time.sleep(1.0)
        for pid in killed:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        state = read_json(posixpath.join(directory, "source.json")) or {}
        for snap in reversed(state.get("snapshots") or []):
            run(["btrfs", "subvolume", "delete", snap], timeout=300, check=False)
        if state.get("snapdir"):
            try:
                os.rmdir(state["snapdir"])
            except OSError:
                pass
    cleanup(op)
    return {"op": op, "killed": len(killed)}


def cleanup(op):
    """Размонтировать всё внутри каталога операции и удалить его (кроме jobs.json прямого приёма)."""
    check_op(op)
    directory = posixpath.join(RUN_DIR, op)
    mounts = [m["target"] for m in parse_mountinfo(read_text("/proc/self/mountinfo"))
              if m["target"].startswith(directory + "/")]
    for target in sorted(mounts, key=len, reverse=True):
        if run(["umount", target], timeout=120, check=False).returncode != 0:
            run(["umount", "-l", target], timeout=60, check=False)
    if os.path.isdir(directory):
        for name in os.listdir(directory):
            path = posixpath.join(directory, name)
            if name == "jobs.json":
                continue
            try:
                if os.path.isdir(path) and not os.path.ismount(path):
                    os.rmdir(path)
                elif os.path.isfile(path):
                    os.unlink(path)
            except OSError:
                pass
        try:
            os.rmdir(directory)
        except OSError:
            pass
    return {"op": op}


# --- Точка входа ------------------------------------------------------------------------------


def main(argv, source=""):
    if os.geteuid() != 0:
        return reply({"error": "Нужны права root"}, 1)
    command = argv[0] if argv else ""
    streaming = command in ("send",)
    try:
        if command == "inspect" and len(argv) == 1:
            return reply(inspect())
        if command == "lease" and len(argv) == 3:
            return reply(lease(argv[1], as_int(argv[2], 3600)))
        if command == "unlease" and len(argv) == 2:
            return reply(unlease(argv[1]))
        if command == "prepare" and len(argv) == 2:
            return reply(prepare(decode_arg(argv[1])))
        if command == "send" and len(argv) == 2:
            return send(decode_arg(argv[1]))
        if command == "receive" and len(argv) == 2:
            return receive(decode_arg(argv[1]))
        if command == "undo" and len(argv) == 2:
            return reply(undo(decode_arg(argv[1])))
        if command == "finalize" and len(argv) == 2:
            return reply(finalize(decode_arg(argv[1])))
        if command == "authorize-add" and len(argv) == 2:
            return reply(authorize_add(decode_arg(argv[1])))
        if command == "authorize-remove" and len(argv) == 2:
            return reply(authorize_remove(argv[1]))
        if command == "direct-entry" and len(argv) == 2:
            return direct_entry(argv[1])
        if command == "send-direct" and len(argv) == 2:
            return send_direct(decode_arg(argv[1]))
        if command == "cancel" and len(argv) == 2:
            return reply(cancel(argv[1]))
        if command == "cleanup" and len(argv) == 2:
            return reply(cleanup(argv[1]))
        if command == "offline-prepare" and len(argv) == 2:
            return reply(offline_prepare(decode_arg(argv[1])))
        if command == "offline-restore" and len(argv) == 2:
            return reply(offline_restore(decode_arg(argv[1])))
        if command == "offline-abort" and len(argv) == 2:
            return reply(offline_abort(decode_arg(argv[1])))
        if command == "reboot" and len(argv) == 1:
            return reply(reboot_host())
        if command == "boot-id" and len(argv) == 1:
            return reply({"boot_id": boot_id()})
        return reply({"error": "Неизвестная команда"}, 2)
    except (OpError, KeyError) as error:
        text = str(error) if isinstance(error, OpError) else "Не хватает параметра %s" % error
        if streaming:
            emit(ERROR_MARK, text)
            return 1
        return reply({"error": text}, 1)
    except Exception as error:  # noqa: BLE001 - причина уходит ядру одной строкой
        text = "%s: %s" % (type(error).__name__, error)
        if streaming:
            emit(ERROR_MARK, text)
            return 1
        return reply({"error": text}, 1)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:], globals().get("SOURCE", "")))
