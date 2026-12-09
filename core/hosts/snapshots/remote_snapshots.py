"""Снимки файловых систем хоста для инструмента «Снимки ФС» (btrfs и ext4).

Скрипт выполняется на хосте от root, только стандартная библиотека (Python 3.8+).
Ядро передаёт его текст через stdin (``python3 -I -c <загрузчик> <команда>``),
ответ - одна строка ``DNOSNAP|<json>``.

Команды:
- ``scan`` - тома ``/`` и ``/home``, их поддержка, снимки и текущая операция;
- ``start <json в base64>`` - запустить операцию (создание, удаление, восстановление)
  временной службой systemd: она переживает обрыв SSH и перезапуск ядра;
- ``run <файл операции>`` - сама операция (её запускает ``start``).

Ход операции - файл ``/run/dno-tool/snapshots/<op>.json`` (читается без прав root),
отмена - файл ``<op>.cancel`` рядом с ним.

Хранилище снимков:
- btrfs: верхний том (subvolid=5) монтируется на время операции, снимки -
  ``<верх>/.dno-snapshots/<цель>/<id>/snapshot`` (том только для чтения) и ``info.json``;
  восстановление подменяет том цели (переименование), прежний том остаётся снимком
  «до восстановления», действует после перезагрузки;
- ext4 и другие: копия rsync ``<точка монтирования>/.dno-snapshots/<цель>/<id>/data``
  с жёсткими ссылками на предыдущий снимок (место занимают только изменения);
  восстановление - rsync с удалением лишнего поверх цели, после начала копирования
  не прерывается.
"""

import base64
import gzip
import json
import os
import posixpath
import re
import shutil
import subprocess
import sys
import threading
import time
import zlib

MARK = "DNOSNAP|"
PROGRESS_MARK = "DNOSNAP-PROGRESS|"
ERROR_MARK = "DNOSNAP-ERROR|"
# Папки пользователя: кэш и корзина в архив по умолчанию не входят.
PROFILE_SKIP = ("./.cache", "./.local/share/Trash", "./.thumbnails")
USER_RE = re.compile(r"^[a-z_][a-z0-9_.-]{0,31}\$?$", re.IGNORECASE)
RUN_DIR = "/run/dno-tool/snapshots"
STORE = ".dno-snapshots"
TARGETS = (("root", "/"), ("home", "/home"))
RSYNC_FS = ("ext4", "ext3", "ext2", "xfs")
ACTIONS = ("create", "delete", "restore")
# Код rsync 24: часть файлов исчезла во время копирования (живая система) - не ошибка.
RSYNC_OK = (0, 24)
# Корень: служебные и временные каталоги не копируются и при восстановлении не трогаются.
ROOT_EXCLUDES = ("/proc/*", "/sys/*", "/dev/*", "/run/*", "/tmp/*", "/mnt/*", "/media/*",
                 "/lost+found", "/home/*", "/swapfile")
HOME_EXCLUDES = ("/lost+found",)
ID_RE = re.compile(r"^[0-9A-Za-z][0-9A-Za-z._-]{0,63}$")


class OpError(Exception):
    """Ошибка операции с понятным текстом для окна."""


class Cancelled(Exception):
    """Операция отменена пользователем."""


# --- Разбор системных файлов ---------------------------------------------------------------


def _unescape(value):
    """Путь из mountinfo/fstab: восьмеричные последовательности вроде \\040."""
    return re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), value)


def parse_mountinfo(text):
    """Точки монтирования: target, root, fstype, source, options (словарь опций)."""
    mounts = []
    for line in text.splitlines():
        parts = line.split()
        if "-" not in parts:
            continue
        sep = parts.index("-")
        if sep < 6 or len(parts) < sep + 3:
            continue
        options = {}
        for chunk in (parts[5] + "," + (parts[sep + 3] if len(parts) > sep + 3 else "")).split(","):
            if not chunk:
                continue
            key, _, value = chunk.partition("=")
            options[key] = _unescape(value) if value else True
        mounts.append({
            "root": _unescape(parts[3]),
            "target": _unescape(parts[4]),
            "fstype": parts[sep + 1],
            "source": _unescape(parts[sep + 2]),
            "options": options,
        })
    return mounts


def parse_fstab(text):
    """Строки fstab: spec, file, vfstype, options (словарь)."""
    entries = []
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) < 4:
            continue
        options = {}
        for chunk in parts[3].split(","):
            key, _, value = chunk.partition("=")
            options[key] = value if value else True
        entries.append({"spec": parts[0], "file": _unescape(parts[1]), "vfstype": parts[2], "options": options})
    return entries


def parse_cmdline_rootflags(text):
    """Опции ``rootflags=`` строки ядра (словарь) или None, если их нет."""
    for token in text.split():
        if token.startswith("rootflags="):
            options = {}
            for chunk in token[len("rootflags="):].split(","):
                key, _, value = chunk.partition("=")
                options[key] = value if value else True
            return options
    return None


def is_under(path, parent):
    """Путь лежит внутри каталога parent (или совпадает с ним)."""
    if parent == "/":
        return path.startswith("/")
    return path == parent or path.startswith(parent.rstrip("/") + "/")


def mount_of(mounts, path):
    """Точка монтирования, содержащая путь (последняя из совпадающих - верхняя)."""
    best = None
    for mount in mounts:
        if is_under(path, mount["target"]):
            if best is None or len(mount["target"]) >= len(best["target"]):
                best = mount
    return best


def option_text(options, key):
    value = options.get(key)
    return "" if value is None or value is True else str(value)


def subvol_name(value):
    """Имя тома btrfs без начальной косой: ``/root`` -> ``root``."""
    return str(value or "").strip("/")


def parse_progress(text):
    """Последний процент хода rsync ``--info=progress2`` в куске вывода или None."""
    found = re.findall(r"(?:^|\s)(\d{1,3})%(?:\s|$)", text)
    if not found:
        return None
    value = int(found[-1])
    return value if 0 <= value <= 100 else None


def parse_transfer_size(text):
    """Объём передачи из ``rsync --stats`` (байты) или None."""
    match = re.search(r"Total transferred file size:\s*([\d,.]+)\s*bytes", text)
    if not match:
        return None
    digits = re.sub(r"\D", "", match.group(1))
    return int(digits) if digits else None


def find_subvol_root(path, mount):
    """Ближайший каталог-корень тома btrfs, содержащий путь (у корня тома номер inode 256)."""
    current = path
    stop = mount["target"]
    while True:
        try:
            if os.lstat(current).st_ino == 256:
                return current
        except OSError:
            pass
        if current == stop or current == "/":
            return stop
        current = posixpath.dirname(current.rstrip("/")) or "/"


def nested_excludes(listing, mount, source, target_path):
    """Вложенные тома внутри цели как исключения rsync (относительно цели).

    В снимок тома вложенные тома не входят (на их месте пустые каталоги): без исключения
    восстановление с --delete очистило бы их. listing - вывод ``btrfs subvolume list``
    (пути от верхнего тома), mount - точка монтирования, где лежит source.
    """
    mount_root = mount["root"].rstrip("/")
    point = mount["target"].rstrip("/")
    source_top = mount_root + source[len(point):] if is_under(source, mount["target"]) else mount_root
    source_top = source_top.rstrip("/")
    base = target_path.rstrip("/")
    result = []
    for line in listing.splitlines():
        match = re.search(r" path (?:<FS_TREE>/)?(.+)$", line)
        if not match:
            continue
        top_path = "/" + match.group(1).strip("/")
        if not top_path.startswith(source_top + "/"):
            continue
        live = point + top_path[len(mount_root):]
        if live == target_path or not is_under(live, target_path):
            continue
        rel = live[len(base):] if base else live
        if ("/" + STORE) in rel:
            continue
        result.append(rsync_pattern(rel.rstrip("/")))
    return result


def rsync_pattern(path):
    """Путь как шаблон rsync: символы шаблона экранируются."""
    return re.sub(r"([*?\[\]\\])", r"\\\1", path)


def rsync_excludes(target, target_path, mounts, store_dir):
    """Исключения rsync относительно корня передачи (цели).

    Содержимое чужих точек монтирования внутри цели исключается всегда: иначе
    восстановление с ``--delete`` стёрло бы, например, раздел EFI.
    """
    excludes = list(ROOT_EXCLUDES if target == "root" else HOME_EXCLUDES)
    base = target_path.rstrip("/")
    if is_under(store_dir, target_path):
        rel = store_dir[len(base):]
        excludes.append(rsync_pattern("/" + rel.strip("/").split("/")[0]))
    for mount in mounts:
        point = mount["target"]
        if point == target_path or not is_under(point, target_path):
            continue
        excludes.append(rsync_pattern(point[len(base):].rstrip("/")) + "/*")
    seen = set()
    return [item for item in excludes if not (item in seen or seen.add(item))]


# --- Хост ----------------------------------------------------------------------------------


def read_text(path, default=""):
    try:
        with open(path, encoding="utf-8", errors="replace") as handle:
            return handle.read()
    except OSError:
        return default


def boot_id():
    return read_text("/proc/sys/kernel/random/boot_id").strip()


def run(command, timeout=600, check=True):
    """Команда без оболочки; ошибка - OpError с концом вывода."""
    env = dict(os.environ, LC_ALL="C", LANG="C")
    try:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                universal_newlines=True, timeout=timeout, env=env)
    except FileNotFoundError:
        raise OpError("Не найдена программа %s" % command[0])
    except subprocess.TimeoutExpired:
        raise OpError("Команда %s не завершилась за %d с" % (command[0], timeout))
    if check and result.returncode != 0:
        tail = (result.stderr or result.stdout or "").strip().splitlines()[-3:]
        raise OpError("%s: %s" % (" ".join(command[:3]), " ".join(tail) or "код %d" % result.returncode))
    return result


def write_json(path, data, mode=0o644):
    """Атомарная запись JSON."""
    tmp = "%s.%d.tmp" % (path, os.getpid())
    with open(tmp, "w", encoding="utf-8") as handle:
        json.dump(data, handle, ensure_ascii=False)
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def read_json(path):
    try:
        with open(path, encoding="utf-8") as handle:
            value = json.load(handle)
        return value if isinstance(value, dict) else None
    except (OSError, ValueError):
        return None


def new_id(store):
    base = time.strftime("%Y%m%d-%H%M%S")
    candidate, index = base, 2
    while os.path.lexists(posixpath.join(store, candidate)) or \
            os.path.lexists(posixpath.join(store, candidate + ".partial")):
        candidate = "%s-%d" % (base, index)
        index += 1
    return candidate


def free_bytes(path):
    try:
        stat = os.statvfs(path)
        return stat.f_bavail * stat.f_frsize
    except OSError:
        return None


def size_bytes(path):
    try:
        stat = os.statvfs(path)
        return stat.f_blocks * stat.f_frsize, (stat.f_blocks - stat.f_bfree) * stat.f_frsize
    except OSError:
        return None, None


class System:
    """Сведения о системе: точки монтирования, fstab, строка ядра."""

    def __init__(self, mountinfo=None, fstab=None, cmdline=None, subvol_root=None):
        self.mounts = parse_mountinfo(read_text("/proc/self/mountinfo") if mountinfo is None else mountinfo)
        self.fstab = parse_fstab(read_text("/etc/fstab") if fstab is None else fstab)
        self.rootflags = parse_cmdline_rootflags(read_text("/proc/cmdline") if cmdline is None else cmdline)
        self.subvol_root = subvol_root or find_subvol_root

    def fstab_entry(self, path):
        found = None
        for entry in self.fstab:
            if entry["file"] == path:
                found = entry
        return found

    def target(self, name, path):
        """Описание цели: файловая система, способ, поддержка и причина отказа."""
        info = {"target": name, "path": path, "fstype": "", "backend": "", "device": "", "subvol": "",
                "separate": False, "supported": False, "reason": "", "warnings": [], "pending_reboot": False,
                "store": "", "mount": "", "source": "", "rel": "", "method": ""}
        mount = mount_of(self.mounts, path)
        if mount is None:
            info["reason"] = "Точка монтирования не найдена"
            return info
        info["fstype"] = mount["fstype"]
        info["device"] = mount["source"]
        info["mount"] = mount["target"]
        info["separate"] = mount["target"] == path
        if mount["fstype"] == "btrfs":
            reason = self._btrfs_swap(info, mount, name, path)
            if reason:
                self._btrfs_copy(info, mount, name, path, reason)
        elif mount["fstype"] in RSYNC_FS:
            info["backend"] = "rsync"
            info["supported"] = True
            info["store"] = posixpath.join(mount["target"], STORE, name)
            info["method"] = "копия файлов rsync, восстановление копированием"
            if name == "home" and not info["separate"]:
                info["warnings"].append("/home не отдельный раздел: снимок хранится на корневом разделе")
        else:
            info["reason"] = "Файловая система %s не поддерживается" % mount["fstype"]
        return info

    def _btrfs_swap(self, info, mount, name, path):
        """Подмена тома: цель - отдельный именованный том, его имя задают fstab и строка ядра.

        Возвращает пустую строку, если подмена возможна, иначе причину (тогда - копирование).
        """
        options = mount["options"]
        current = subvol_name(option_text(options, "subvol"))
        if not info["separate"]:
            return "%s входит в том %s" % (path, mount["target"])
        if not current or option_text(options, "subvolid") == "5":
            return "%s - верхний том btrfs" % path
        entry = self.fstab_entry(path)
        if entry is None:
            return "нет строки %s в /etc/fstab" % path
        wanted = subvol_name(option_text(entry["options"], "subvol"))
        if not wanted or option_text(entry["options"], "subvolid"):
            return "/etc/fstab монтирует %s не по имени тома" % path
        if name == "root":
            flags = self.rootflags
            if flags is None or option_text(flags, "subvolid") or subvol_name(option_text(flags, "subvol")) != wanted:
                return "строка ядра не задаёт rootflags=subvol=%s" % wanted
        info["backend"] = "btrfs"
        info["subvol"] = wanted
        info["supported"] = True
        info["method"] = "снимок тома btrfs, восстановление подменой тома"
        if current != wanted:
            # Том цели уже подменён восстановлением, система ещё работает с прежним.
            info["pending_reboot"] = True
        return ""

    def _btrfs_copy(self, info, mount, name, path, reason):
        """Снимок тома, в котором лежит цель; восстановление - копирование rsync из снимка."""
        source = self.subvol_root(path, mount)
        rel = path[len(source):].strip("/") if is_under(path, source) else ""
        info["backend"] = "btrfs-copy"
        info["supported"] = True
        info["source"] = source
        info["rel"] = rel
        info["store"] = posixpath.join(source, STORE, name)
        info["method"] = "снимок тома btrfs %s, восстановление копированием (%s)" % (source, reason)


# --- Хранилище -----------------------------------------------------------------------------


def list_snapshots(store, mounted=()):
    """Снимки цели из каталога хранилища, новые первыми."""
    items = []
    try:
        names = os.listdir(store)
    except OSError:
        return items
    for name in names:
        if not ID_RE.match(name) or name.endswith(".partial"):
            continue
        info = read_json(posixpath.join(store, name, "info.json"))
        if not info:
            continue
        try:
            created = float(info.get("created") or 0)
        except (TypeError, ValueError):
            created = 0.0
        items.append({
            "id": name,
            "name": str(info.get("name") or ""),
            "comment": str(info.get("comment") or ""),
            "created": created,
            "kind": str(info.get("kind") or "manual"),
            "bytes": info.get("bytes") if isinstance(info.get("bytes"), int) else None,
            "restored_from": str(info.get("restored_from") or ""),
            "mounted": name in mounted,
        })
    items.sort(key=lambda item: (item["created"], item["id"]), reverse=True)
    return items


def restored_marker(store):
    """Восстановление этой цели сделано в текущей загрузке (ждёт перезагрузки)."""
    marker = read_json(posixpath.join(store, "restored.json")) or {}
    current = boot_id()
    return bool(current) and marker.get("boot_id") == current


def ensure_store(store):
    parent = posixpath.dirname(store)
    for path in (parent, store):
        if not os.path.isdir(path):
            os.mkdir(path, 0o700)
    return store


class TopMount:
    """Верхний том btrfs (subvolid=5) во временном каталоге на время работы."""

    def __init__(self, device):
        self.device = device
        self.path = ""

    def __enter__(self):
        os.makedirs(RUN_DIR, 0o755, exist_ok=True)
        self.path = posixpath.join(RUN_DIR, "top.%d.%d" % (os.getpid(), threading.get_ident() % 100000))
        os.makedirs(self.path, 0o700, exist_ok=True)
        try:
            run(["mount", "-o", "subvolid=5", self.device, self.path], timeout=60)
        except Exception:
            os.rmdir(self.path)
            raise
        return self.path

    def __exit__(self, *_exc):
        if run(["umount", self.path], timeout=60, check=False).returncode != 0:
            run(["umount", "-l", self.path], timeout=60, check=False)
        try:
            os.rmdir(self.path)
        except OSError:
            pass
        return False


def mounted_snapshot_ids(system, target):
    """Снимки цели, которые сейчас смонтированы (том «до восстановления» до перезагрузки)."""
    prefix = "%s/%s/" % (STORE, target)
    ids = set()
    for mount in system.mounts:
        if mount["fstype"] != "btrfs":
            continue
        name = subvol_name(option_text(mount["options"], "subvol"))
        if name.startswith(prefix):
            ids.add(name[len(prefix):].split("/")[0])
    return ids


def scan():
    system = System()
    targets = []
    tops = {}
    try:
        for name, path in TARGETS:
            info = system.target(name, path)
            total, used = size_bytes(path)
            info["size"], info["used"], info["free"] = total, used, free_bytes(path)
            info["snapshots"] = []
            if info["backend"] == "btrfs" and info["supported"]:
                device = info["device"]
                if device not in tops:
                    mount = TopMount(device)
                    tops[device] = (mount, mount.__enter__())
                store = posixpath.join(tops[device][1], STORE, name)
                info["snapshots"] = list_snapshots(store, mounted_snapshot_ids(system, name))
                if restored_marker(store):
                    info["pending_reboot"] = True
                info["store"] = "%s:/%s/%s" % (device, STORE, name)
                info["last_restore"] = read_json(posixpath.join(store, "restored.json"))
            elif info["backend"] in ("rsync", "btrfs-copy") and info["supported"]:
                info["snapshots"] = list_snapshots(info["store"])
                info["last_restore"] = read_json(posixpath.join(info["store"], "restored.json"))
                if restored_marker(info["store"]):
                    info["pending_reboot"] = True
            if info["pending_reboot"]:
                info["warnings"].append("Восстановление ждёт перезагрузки")
            targets.append(info)
    finally:
        for mount, _path in tops.values():
            mount.__exit__(None, None, None)
    return {"boot_id": boot_id(), "targets": targets, "active": active_operation(),
            "users": list_users(active=active_uids())}


def active_operation():
    """Состояние операции, которая сейчас держит замок хоста, или None."""
    current = read_json(posixpath.join(RUN_DIR, "current.json"))
    if not current or not lock_held():
        return None
    return read_json(posixpath.join(RUN_DIR, "%s.json" % current.get("op", ""))) or None


def lock_held():
    import fcntl

    path = posixpath.join(RUN_DIR, "host.lock")
    if not os.path.exists(path):
        return False
    with open(path, "a") as handle:
        try:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            return True
        fcntl.flock(handle, fcntl.LOCK_UN)
    return False


# --- Операции ------------------------------------------------------------------------------


class Operation:
    """Выполнение операции: пункты по очереди, ход в файл состояния раз в секунду."""

    def __init__(self, op):
        self.op = op
        self.op_id = op["op"]
        self.sessions_ended = False
        self.path = posixpath.join(RUN_DIR, "%s.json" % self.op_id)
        self.cancel_path = posixpath.join(RUN_DIR, "%s.cancel" % self.op_id)
        self.items = op.get("items") or []
        self.lock = threading.Lock()
        now = time.time()
        self.state = {
            "op": self.op_id, "action": op["action"], "state": "running", "phase": "Подготовка",
            "percent": 0.0, "item": 0, "items": len(self.items), "target": "", "cancellable": True,
            "error": "", "results": [], "warnings": [], "started": now, "updated": now, "finished": 0,
        }
        self.stop = threading.Event()

    def save(self):
        with self.lock:
            self.state["updated"] = time.time()
            write_json(self.path, self.state)

    def update(self, **values):
        with self.lock:
            self.state.update(values)

    def warn(self, text):
        with self.lock:
            self.state["warnings"].append(text)

    def progress(self, phase=None, percent=None):
        """Ход текущего пункта (0..100) в общий ход операции."""
        with self.lock:
            if phase is not None:
                self.state["phase"] = phase
            if percent is not None:
                count = max(1, len(self.items))
                part = min(100.0, max(0.0, float(percent))) / 100.0
                self.state["percent"] = round((self.state["item"] + part) * 100.0 / count, 1)

    def cancelled(self):
        return bool(self.state.get("cancellable")) and os.path.exists(self.cancel_path)

    def check_cancel(self):
        if self.cancelled():
            raise Cancelled()

    def heartbeat(self):
        while not self.stop.wait(1.0):
            try:
                self.save()
            except OSError:
                pass

    def execute(self):
        import fcntl

        os.makedirs(RUN_DIR, 0o755, exist_ok=True)
        lock = open(posixpath.join(RUN_DIR, "host.lock"), "a")
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            lock.close()
            self.update(state="failed", error="На хосте уже идёт другая операция со снимками", finished=time.time())
            self.save()
            return 1
        write_json(posixpath.join(RUN_DIR, "current.json"), {"op": self.op_id})
        self.save()
        beat = threading.Thread(target=self.heartbeat, daemon=True)
        beat.start()
        try:
            return self._execute_items()
        finally:
            self.stop.set()
            try:
                os.unlink(self.cancel_path)
            except OSError:
                pass
            self.save()
            try:
                os.unlink(posixpath.join(RUN_DIR, "current.json"))
            except OSError:
                pass
            fcntl.flock(lock, fcntl.LOCK_UN)
            lock.close()

    def _execute_items(self):
        system = System()
        ok = True
        for index, item in enumerate(self.items):
            self.update(item=index, target=item.get("target", ""))
            self.progress("Подготовка", 0)
            result = {"target": item.get("target", ""), "ok": False, "error": "", "snapshot": ""}
            try:
                self.check_cancel()
                result["snapshot"] = self.run_item(system, item) or item.get("snapshot", "")
                result["ok"] = True
            except Cancelled:
                result["error"] = "Отменено"
                with self.lock:
                    self.state["results"].append(result)
                self.update(state="cancelled", phase="Отменено", finished=time.time())
                return 1
            except OpError as error:
                result["error"] = str(error)
                ok = False
            except Exception as error:  # noqa: BLE001 - любая ошибка пункта видна в окне
                result["error"] = "%s: %s" % (type(error).__name__, error)
                ok = False
            with self.lock:
                self.state["results"].append(result)
            self.progress(None, 100)
        if not ok:
            failed = [r for r in self.state["results"] if not r["ok"]]
            self.update(state="failed", phase="Ошибка", finished=time.time(),
                        error="; ".join("%s: %s" % (r["target"], r["error"]) for r in failed))
            return 1
        if self.op["action"] == "restore" and self.op.get("reboot"):
            self.update(state="rebooting", phase="Перезагрузка", percent=100.0, finished=time.time())
            self.save()
            run(["systemctl", "--no-block", "reboot"], timeout=30, check=False)
            return 0
        self.update(state="done", phase="Готово", percent=100.0, finished=time.time())
        return 0

    def end_user_sessions(self):
        """Перед восстановлением /home (op logout): завершить сеансы пользователей, один раз за операцию."""
        if not self.op.get("logout") or self.sessions_ended:
            return
        self.sessions_ended = True
        self.progress("Завершение сеансов пользователей", 0)
        ended, warnings = end_sessions()
        if ended:
            self.warn("Завершены сеансы: %s" % ", ".join(ended))
        for text in warnings:
            self.warn(text)

    def run_item(self, system, item):
        target = item.get("target")
        path = dict(TARGETS).get(target)
        if path is None:
            raise OpError("Неизвестная цель %s" % target)
        info = system.target(target, path)
        if not info["supported"]:
            raise OpError(info["reason"])
        action = self.op["action"]
        snapshot = str(item.get("snapshot") or "")
        if info["backend"] == "btrfs":
            with TopMount(info["device"]) as top:
                store = posixpath.join(top, STORE, target)
                if action != "delete" and (info["pending_reboot"] or restored_marker(store)):
                    raise OpError("Сначала перезагрузите хост: прошлое восстановление ещё не применено")
                if action == "restore" and target == "home":
                    self.end_user_sessions()
                if action == "create":
                    return self.btrfs_create(top, store, info)
                if action == "delete":
                    return self.btrfs_delete(system, store, target, snapshot)
                return self.btrfs_restore(top, store, info, snapshot)
        store = info["store"]
        if action != "delete" and restored_marker(store):
            raise OpError("Сначала перезагрузите хост: прошлое восстановление ещё не применено")
        if action == "restore" and target == "home":
            self.end_user_sessions()
        if info["backend"] == "btrfs-copy":
            if action == "create":
                return self.btrfs_create(info["source"], store, info)
            if action == "delete":
                return self.btrfs_delete(system, store, target, snapshot)
            return self.btrfs_copy_restore(system, store, info, snapshot)
        if action == "create":
            return self.rsync_create(system, store, info)
        if action == "delete":
            return self.plain_delete(store, snapshot)
        return self.rsync_restore(system, store, info, snapshot)

    def info_json(self, target, fstype, kind="manual", **extra):
        data = {"target": target, "name": str(self.op.get("name") or ""),
                "comment": str(self.op.get("comment") or ""), "created": time.time(),
                "fstype": fstype, "kind": kind}
        data.update(extra)
        return data

    @staticmethod
    def snapshot_dir(store, snapshot):
        if not ID_RE.match(snapshot or "") or snapshot.endswith(".partial"):
            raise OpError("Неверный снимок %r" % snapshot)
        path = posixpath.join(store, snapshot)
        if not os.path.isfile(posixpath.join(path, "info.json")):
            raise OpError("Снимок %s не найден" % snapshot)
        return path

    # btrfs.

    def btrfs_create(self, top, store, info, **extra):
        """Снимок только для чтения: top - верхний том (подмена) или сам том (копирование)."""
        ensure_store(store)
        free = free_bytes(top)
        if free is not None and free < (1 << 30):
            self.warn("%s: свободно меньше 1 ГиБ" % info["path"])
        snapshot = new_id(store)
        folder = posixpath.join(store, snapshot)
        os.mkdir(folder, 0o700)
        self.progress("Создание снимка", 10)
        volume = posixpath.join(folder, "snapshot")
        try:
            source = top if info.get("backend") == "btrfs-copy" else posixpath.join(top, info["subvol"])
            run(["btrfs", "subvolume", "snapshot", "-r", source, volume])
            write_json(posixpath.join(folder, "info.json"), self.info_json(info["target"], "btrfs", **extra), 0o600)
        except Exception:
            if os.path.isdir(volume):
                run(["btrfs", "subvolume", "delete", volume], check=False)
            shutil.rmtree(folder, ignore_errors=True)
            raise
        return snapshot

    def btrfs_delete(self, system, store, target, snapshot):
        folder = self.snapshot_dir(store, snapshot)
        if snapshot in mounted_snapshot_ids(system, target):
            raise OpError("Снимок %s сейчас смонтирован: удалите его после перезагрузки" % snapshot)
        self.progress("Удаление", 10)
        volume = posixpath.join(folder, "snapshot")
        if os.path.isdir(volume):
            run(["btrfs", "subvolume", "delete", volume])
        shutil.rmtree(folder)
        return snapshot

    def btrfs_restore(self, top, store, info, snapshot):
        folder = self.snapshot_dir(store, snapshot)
        source = posixpath.join(folder, "snapshot")
        if not os.path.isdir(source):
            raise OpError("Том снимка %s не найден" % snapshot)
        current = posixpath.join(top, info["subvol"])
        fresh = current + ".dno-new"
        self.progress("Восстановление", 10)
        if os.path.lexists(fresh):
            run(["btrfs", "subvolume", "delete", fresh])
        run(["btrfs", "subvolume", "snapshot", source, fresh])
        self.update(cancellable=False)
        # Вложенные тома в снимок не входят: они переезжают в новый том на свои места.
        nested = []
        listing = run(["btrfs", "subvolume", "list", "-o", current], check=False).stdout or ""
        prefix = info["subvol"] + "/"
        for line in listing.splitlines():
            match = re.search(r" path (.+)$", line)
            if match and match.group(1).startswith(prefix):
                rel = match.group(1)[len(prefix):]
                if not rel.startswith(STORE):
                    nested.append(rel)
        backup = posixpath.join(store, new_id(store))
        ensure_store(store)
        os.mkdir(backup, 0o700)
        moved = []
        renamed = False
        try:
            self.progress("Восстановление", 40)
            for rel in sorted(nested, key=len):
                place = posixpath.join(fresh, rel)
                if os.path.isdir(place) and not os.listdir(place):
                    os.rmdir(place)
                if not os.path.lexists(place):
                    os.makedirs(posixpath.dirname(place), exist_ok=True)
                    os.rename(posixpath.join(current, rel), place)
                    moved.append(rel)
            write_json(posixpath.join(backup, "info.json"), self.info_json(
                info["target"], "btrfs", kind="pre-restore", restored_from=snapshot,
                name="До восстановления", comment="Перед восстановлением снимка %s" % snapshot), 0o600)
            os.rename(current, posixpath.join(backup, "snapshot"))
            renamed = True
            os.rename(fresh, current)
        except Exception:
            if renamed and not os.path.lexists(current):
                os.rename(posixpath.join(backup, "snapshot"), current)
                renamed = False
            for rel in moved:
                try:
                    os.rename(posixpath.join(fresh, rel), posixpath.join(current, rel))
                except OSError:
                    pass
            if not renamed:
                shutil.rmtree(backup, ignore_errors=True)
            raise
        self.progress("Восстановление", 90)
        grub = posixpath.join("boot", "grub2", "grub.cfg")
        if os.path.isfile(posixpath.join(backup, "snapshot", grub)) and not os.path.isfile(posixpath.join(current, grub)):
            self.warn("%s: в снимке нет /boot/grub2/grub.cfg" % info["path"])
        run(["btrfs", "filesystem", "sync", top], check=False)
        write_json(posixpath.join(store, "restored.json"),
                   {"boot_id": boot_id(), "snapshot": snapshot, "time": time.time()})
        return snapshot

    def btrfs_copy_restore(self, system, store, info, snapshot):
        """Снимок текущего состояния, затем копирование rsync из выбранного снимка на место."""
        folder = self.snapshot_dir(store, snapshot)
        source = posixpath.join(folder, "snapshot", info["rel"]) if info["rel"] else posixpath.join(folder, "snapshot")
        if not os.path.isdir(source):
            raise OpError("Данные снимка %s не найдены" % snapshot)
        target, path = info["target"], info["path"]
        self.progress("Снимок текущего состояния", 0)
        self.btrfs_create(info["source"], store, info, kind="pre-restore", restored_from=snapshot,
                          name="До восстановления", comment="Перед восстановлением снимка %s" % snapshot)
        mount = mount_of(system.mounts, info["source"]) or {"root": "/", "target": "/"}
        listing = run(["btrfs", "subvolume", "list", info["source"]], check=False).stdout or ""
        excludes = rsync_excludes(target, path, system.mounts, store) + nested_excludes(listing, mount, info["source"], path)
        args = ["-aAXH", "--numeric-ids", "--delete"] + ["--exclude=%s" % item for item in excludes]
        dest = path.rstrip("/") + "/"
        self.progress("Оценка объёма", 0)
        self.check_space(path, self.rsync_dry(args + [source + "/", dest]))
        self.check_cancel()
        # Дальше система меняется: прерванное копирование оставило бы её наполовину прежней.
        self.update(cancellable=False)
        self.rsync(args + ["--info=progress2", "--no-inc-recursive", source + "/", dest], "Восстановление")
        write_json(posixpath.join(store, "restored.json"),
                   {"boot_id": boot_id(), "snapshot": snapshot, "time": time.time()})
        return snapshot

    # rsync.

    def rsync(self, args, phase):
        """rsync с ходом progress2; отмена завершает процесс (пока это разрешено)."""
        env = dict(os.environ, LC_ALL="C", LANG="C")
        try:
            process = subprocess.Popen(["rsync"] + args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        except FileNotFoundError:
            raise OpError("На хосте не установлен rsync")
        errors = []

        def drain():
            for line in iter(process.stderr.readline, b""):
                errors.append(line.decode("utf-8", "replace").rstrip())
                del errors[:-20]

        reader = threading.Thread(target=drain, daemon=True)
        reader.start()
        tail = b""
        self.progress(phase, 0)
        while True:
            chunk = os.read(process.stdout.fileno(), 4096)
            if not chunk:
                break
            tail = (tail + chunk)[-512:]
            percent = parse_progress(tail.replace(b"\r", b"\n").decode("ascii", "replace"))
            if percent is not None:
                self.progress(phase, percent)
            if self.cancelled():
                process.terminate()
        code = process.wait()
        reader.join(2)
        if self.cancelled():
            raise Cancelled()
        if code not in RSYNC_OK:
            raise OpError("rsync завершился с кодом %d: %s" % (code, " ".join(errors[-3:])))

    def rsync_dry(self, args):
        # Оценке нужны только размеры: с -A/-X пробный проход читает атрибуты ещё не
        # созданных каталогов назначения и завершается кодом 23.
        args = [arg.replace("A", "").replace("X", "") if re.match(r"^-a[A-Za-z]*$", arg) else arg for arg in args]
        result = run(["rsync", "-n", "--stats"] + args, timeout=3600, check=False)
        if result.returncode not in RSYNC_OK:
            tail = (result.stderr or "").strip().splitlines()[-3:]
            raise OpError("Оценка rsync: %s" % (" ".join(tail) or "код %d" % result.returncode))
        return parse_transfer_size(result.stdout) or 0

    def check_space(self, path, need):
        free = free_bytes(path)
        if free is not None and free < need * 1.05 + (64 << 20):
            raise OpError("Недостаточно места: нужно %.1f ГиБ, свободно %.1f ГиБ" % (need / 2 ** 30, free / 2 ** 30))

    def rsync_create(self, system, store, info):
        ensure_store(store)
        target, path = info["target"], info["path"]
        previous = [item for item in list_snapshots(store) if os.path.isdir(posixpath.join(store, item["id"], "data"))]
        snapshot = new_id(store)
        partial = posixpath.join(store, snapshot + ".partial")
        args = ["-aAXHx", "--numeric-ids"]
        args += ["--exclude=%s" % item for item in rsync_excludes(target, path, system.mounts, store)]
        if previous:
            args.append("--link-dest=%s" % posixpath.join(store, previous[0]["id"], "data"))
        source = path.rstrip("/") + "/"
        dest = posixpath.join(partial, "data") + "/"
        self.progress("Оценка объёма", 0)
        need = self.rsync_dry(args + [source, dest])
        self.check_space(store, need)
        self.check_cancel()
        os.mkdir(partial, 0o700)
        try:
            self.rsync(args + ["--info=progress2", "--no-inc-recursive", source, dest], "Копирование")
            write_json(posixpath.join(partial, "info.json"), self.info_json(target, info["fstype"], bytes=need), 0o600)
            os.rename(partial, posixpath.join(store, snapshot))
        except BaseException:
            shutil.rmtree(partial, ignore_errors=True)
            raise
        return snapshot

    def rsync_restore(self, system, store, info, snapshot):
        data = posixpath.join(self.snapshot_dir(store, snapshot), "data")
        if not os.path.isdir(data):
            raise OpError("Данные снимка %s не найдены" % snapshot)
        target, path = info["target"], info["path"]
        args = ["-aAXH", "--numeric-ids", "--delete"]
        args += ["--exclude=%s" % item for item in rsync_excludes(target, path, system.mounts, store)]
        dest = path.rstrip("/") + "/"
        self.progress("Оценка объёма", 0)
        self.check_space(path, self.rsync_dry(args + [data + "/", dest]))
        self.check_cancel()
        # Дальше система меняется: прерванное копирование оставило бы её наполовину прежней.
        self.update(cancellable=False)
        self.rsync(args + ["--info=progress2", "--no-inc-recursive", data + "/", dest], "Восстановление")
        write_json(posixpath.join(store, "restored.json"),
                   {"boot_id": boot_id(), "snapshot": snapshot, "time": time.time()})
        return snapshot

    def plain_delete(self, store, snapshot):
        folder = self.snapshot_dir(store, snapshot)
        self.progress("Удаление", 10)
        shutil.rmtree(folder)
        return snapshot


# --- Папки пользователей ------------------------------------------------------------------


def uid_min():
    for line in read_text("/etc/login.defs").splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0] == "UID_MIN" and parts[1].isdigit():
            return int(parts[1])
    return 1000


def list_users(passwd=None, exists=os.path.isdir, active=None):
    """Обычные пользователи с домашним каталогом: имя, uid, gid, каталог, вошёл ли в систему.

    active - uid пользователей с сеансом logind (кроме сеанса этого процесса, см. active_uids);
    None - logind недоступен, признак входа - каталог /run/user/<uid>.
    """
    low = uid_min()
    users = []
    for line in (read_text("/etc/passwd") if passwd is None else passwd).splitlines():
        parts = line.split(":")
        if len(parts) < 7:
            continue
        try:
            uid, gid = int(parts[2]), int(parts[3])
        except ValueError:
            continue
        home, shell = parts[5], parts[6]
        if uid < low or uid >= 60000 or not home.startswith("/") or home == "/":
            continue
        if shell.endswith(("nologin", "false")) or not exists(home):
            continue
        logged_in = uid in active if active is not None else exists("/run/user/%d" % uid)
        users.append({"name": parts[0], "uid": uid, "gid": gid, "home": home.rstrip("/") or "/",
                      "logged_in": logged_in})
    return users


def find_user(name):
    if not USER_RE.match(name or ""):
        raise OpError("Неверное имя пользователя %r" % name)
    for user in list_users(exists=lambda path: True):
        if user["name"] == name:
            active = active_uids()
            user["logged_in"] = (user["uid"] in active if active is not None
                                 else os.path.isdir("/run/user/%d" % user["uid"]))
            return user
    raise OpError("На хосте нет пользователя %s" % name)


# --- Сеансы пользователей ------------------------------------------------------------------

# Штатный выход (Plasma сохраняет настройки и останавливает свои службы), затем принудительный.
LOGOUT_GRACE = 20
LOGOUT_TERMINATE = 10
LOGOUT_KILL = 5
# Службы systemd --user (оболочку Plasma 6) logind останавливает через UserStopDelaySec после выхода.
USER_MANAGER_WAIT = 15
SESSION_ID_RE = re.compile(r"^[A-Za-z0-9_-]+$")


def loginctl(*args):
    return run(["loginctl"] + list(args) + ["--no-pager", "--no-ask-password"], timeout=30, check=False)


def own_session():
    """Сеанс logind этого процесса (SSH ядра) или пустая строка (временная служба systemd)."""
    for line in read_text("/proc/self/cgroup").splitlines():
        match = re.search(r"/session-([A-Za-z0-9_-]+)\.scope", line)
        if match:
            return match.group(1)
    return ""


def session_ids():
    """Номера сеансов logind; None - список не получен."""
    if not shutil.which("loginctl"):
        return None
    result = loginctl("list-sessions", "--no-legend")
    if result.returncode != 0:
        return None
    ids = []
    for line in (result.stdout or "").splitlines():
        parts = line.split()
        if parts and SESSION_ID_RE.match(parts[0]):
            ids.append(parts[0])
    return ids


def list_sessions():
    """Сеансы пользователей (не экрана входа): id, имя, uid, тип, удалённый ли, рабочий стол.

    None - logind недоступен.
    """
    ids = session_ids()
    if ids is None:
        return None
    sessions = []
    for sid in ids:
        result = loginctl("show-session", sid, "--property=Name", "--property=User", "--property=Class",
                          "--property=Type", "--property=Remote", "--property=Desktop")
        if result.returncode != 0:
            continue  # сеанс закрылся между вызовами
        values = dict(line.split("=", 1) for line in (result.stdout or "").splitlines() if "=" in line)
        if not values.get("Class", "").startswith("user") or not values.get("User", "").isdigit():
            continue
        sessions.append({"id": sid, "name": values.get("Name", ""), "uid": int(values["User"]),
                         "type": values.get("Type", ""), "remote": values.get("Remote") == "yes",
                         "desktop": values.get("Desktop", "")})
    return sessions


def active_uids():
    """uid пользователей с сеансом, кроме сеанса этого процесса (вход ядра по SSH не в счёт).

    None - logind недоступен.
    """
    sessions = list_sessions()
    if sessions is None:
        return None
    own = own_session()
    return set(item["uid"] for item in sessions if item["id"] != own)


def wait_sessions(ids, seconds):
    """Ждать закрытия сеансов; возвращает номера тех, что остались."""
    deadline = time.time() + seconds
    pending = list(ids)
    while pending:
        current = session_ids()
        if current is not None:
            pending = [sid for sid in pending if sid in current]
        if not pending or time.time() >= deadline:
            break
        time.sleep(0.5)
    return pending


def kde_logout(session):
    """Штатный выход Plasma через шину сеанса пользователя; False - не получилось."""
    if not shutil.which("runuser") or not shutil.which("busctl"):
        return False
    result = run(["runuser", "-u", session["name"], "--", "busctl",
                  "--address=unix:path=/run/user/%d/bus" % session["uid"], "--timeout=5",
                  "call", "org.kde.Shutdown", "/Shutdown", "org.kde.Shutdown", "logout"], timeout=30, check=False)
    return result.returncode == 0


def stop_user_managers(users):
    """Службы systemd --user пользователей без сеансов (users: uid -> имя) остановить, если logind не успел.

    У пользователя с linger службы живут и без сеанса (например, удалённая запись): они не
    трогаются, об этом - предупреждение.
    """
    warnings = []
    waiting = {}
    for uid, name in users.items():
        if os.path.exists("/var/lib/systemd/linger/%s" % name):
            warnings.append("%s: включён linger, службы пользователя продолжают работать" % name)
        else:
            waiting[uid] = name
    deadline = time.time() + USER_MANAGER_WAIT
    while waiting and time.time() < deadline:
        for uid in list(waiting):
            state = (run(["systemctl", "is-active", "user@%d.service" % uid], timeout=30, check=False).stdout or "").strip()
            if state not in ("active", "activating", "deactivating", "reloading"):
                del waiting[uid]
        if waiting:
            time.sleep(1)
    for uid, name in waiting.items():
        if run(["systemctl", "stop", "user@%d.service" % uid], timeout=60, check=False).returncode != 0:
            warnings.append("%s: службы пользователя не остановлены" % name)
    return warnings


def soft_run(command, timeout=30):
    """Команда, чей сбой не ошибка: пустой вывод и код -1 вместо исключения."""
    try:
        return run(command, timeout=timeout, check=False)
    except OpError as error:
        return subprocess.CompletedProcess(command, -1, "", str(error))


def nm_values(text):
    """Значения списка nmcli -g: через запятую, двоеточие, запятая и обратная косая внутри экранированы."""
    items, current, escaped = [], "", False
    for char in (text or "").strip():
        if escaped:
            current += char
            escaped = False
        elif char == "\\":
            escaped = True
        elif char == ",":
            items.append(current)
            current = ""
        else:
            current += char
    items.append(current)
    return [item.strip() for item in items if item.strip()]


def network_owners():
    """Подключение NetworkManager, по которому ядро видит хост, если оно разрешено только отдельным
    пользователям: {"dev", "name", "users"}; иначе None.

    Такое подключение (например Wi-Fi, сохранённый «только для меня») NetworkManager отключает, как
    только у его пользователей не остаётся сеансов: их завершение оборвало бы связь посреди операции.
    """
    if not shutil.which("nmcli"):
        return None
    bits = os.environ.get("SSH_CONNECTION", "").split()
    peer = bits[0] if bits and re.match(r"^[0-9A-Fa-f.:]{2,45}$", bits[0]) else ""
    route = []
    for args in (["route", "get", peer] if peer else None, ["route", "show", "default"]):
        if not args or route:
            continue
        try:
            data = json.loads(soft_run(["ip", "-j"] + args).stdout or "[]")
        except ValueError:
            data = []
        route = data if isinstance(data, list) else []
    dev = str(route[0].get("dev") or "") if route and isinstance(route[0], dict) else ""
    if not dev or not re.match(r"^[0-9A-Za-z._@:-]{1,32}$", dev):
        return None
    result = soft_run(["nmcli", "-g", "GENERAL.CON-UUID", "device", "show", dev])
    uuid = (result.stdout or "").strip()
    if result.returncode != 0 or not re.match(r"^[0-9A-Fa-f-]{8,64}$", uuid):
        return None
    result = soft_run(["nmcli", "-g", "connection.id,connection.permissions", "connection", "show", "uuid", uuid])
    lines = (result.stdout or "").splitlines()
    if result.returncode != 0 or not lines:
        return None
    users = []
    for item in nm_values(lines[1] if len(lines) > 1 else ""):
        kind, _, rest = item.partition(":")
        name = rest.split(":")[0]
        if kind == "user" and name and name not in users:
            users.append(name)
    if not users:
        return None
    name = "".join(nm_values(lines[0].replace(",", "\\,"))) or dev
    return {"dev": dev, "name": name, "users": users}


def network_guard(ending, sessions, own):
    """Отказ до завершения сеансов, если связь с хостом держится на подключении этих пользователей.

    ending - имена пользователей, чьи сеансы будут завершены; sessions - все сеансы. Подключение
    остаётся, пока у одного из его пользователей есть сеанс, который не завершается.
    """
    net = network_owners()
    if not net:
        return
    hit = [name for name in net["users"] if name in ending]
    if not hit:
        return
    if any(item["name"] in net["users"] and item["name"] not in ending and item["id"] != own for item in sessions):
        return
    who = ("пользователю " if len(hit) == 1 else "пользователям ") + ", ".join(hit)
    raise OpError("Связь с хостом идёт через сетевое подключение «%s» (%s), разрешённое только %s: при завершении "
                  "сеанса NetworkManager отключит его, и хост пропадёт из сети посреди операции. Сделайте подключение "
                  "доступным всем пользователям (в его параметрах: «Все пользователи могут подключаться к этой сети», "
                  "пароль хранить для всех) или подключите хост проводом" % (net["name"], net["dev"], who))


def end_sessions(names=None):
    """Завершить сеансы пользователей за этим компьютером (графические и консольные).

    names - имена или None (все обычные пользователи). Сеансы SSH и сеанс этого процесса не
    трогаются: через них работают ядро и администраторы. Plasma выходит штатно, остальные сеансы
    и не вышедшие за LOGOUT_GRACE - terminate-session, затем SIGKILL. Возвращает (имена
    пользователей, чьи сеансы завершены, предупреждения); сеанс не закрылся - OpError.
    """
    sessions = list_sessions()
    if sessions is None:
        raise OpError("Сеансы пользователей не завершить: нет списка сеансов logind (loginctl)")
    own = own_session()
    low = uid_min()
    targets = [item for item in sessions
               if item["id"] != own and not item["remote"] and item["uid"] >= low
               and (names is None or item["name"] in names)]
    if not targets:
        return [], []
    # Ничего не завершено, пока не ясно, что связь с хостом переживёт выход этих пользователей.
    network_guard(set(item["name"] for item in targets), sessions, own)
    graceful = set()
    kde_users = set()
    for item in targets:
        if item["uid"] in kde_users or item["type"] not in ("x11", "wayland"):
            continue
        if item["desktop"].lower().startswith(("kde", "plasma")) and kde_logout(item):
            kde_users.add(item["uid"])
            graceful.add(item["id"])
    for item in targets:
        if item["id"] not in graceful:
            loginctl("terminate-session", item["id"])
    pending = wait_sessions([item["id"] for item in targets], LOGOUT_GRACE if graceful else LOGOUT_TERMINATE)
    if pending:
        for sid in pending:
            loginctl("terminate-session", sid)
        pending = wait_sessions(pending, LOGOUT_TERMINATE)
    if pending:
        for sid in pending:
            loginctl("kill-session", sid, "--signal=SIGKILL")
        pending = wait_sessions(pending, LOGOUT_KILL)
    if pending:
        left = sorted(set(item["name"] for item in targets if item["id"] in pending))
        raise OpError("Не завершились сеансы пользователей: %s" % ", ".join(left))
    ended = dict((item["uid"], item["name"]) for item in targets)
    after = list_sessions() or []
    warnings = []
    alone = {}
    for uid, name in ended.items():
        rest = [item for item in after if item["uid"] == uid]
        if any(item["id"] != own for item in rest):
            warnings.append("%s: остался сеанс SSH, его программы могут менять файлы" % name)
        elif not rest:
            alone[uid] = name
    warnings += stop_user_managers(alone)
    return sorted(set(ended.values())), warnings


def emit_progress(done, total):
    sys.stderr.write("%s%d|%d\n" % (PROGRESS_MARK, done, total))
    sys.stderr.flush()


def tree_size(root, skip):
    """Объём файлов каталога без исключённых путей; пока считается - ход с нулевым итогом."""
    skipped = set(posixpath.normpath(posixpath.join(root, item)) for item in skip)
    total = 0
    beat = time.time()
    for folder, dirs, files in os.walk(root):
        dirs[:] = [d for d in dirs if posixpath.join(folder, d) not in skipped]
        for name in files:
            try:
                total += os.lstat(posixpath.join(folder, name)).st_size
            except OSError:
                pass
        if time.time() - beat > 1.0:
            emit_progress(0, 0)
            beat = time.time()
    return total


def profile_backup(name, options):
    """Архив tar.gz домашнего каталога в stdout; ход - строки в stderr."""
    user = find_user(name)
    home = user["home"]
    if not os.path.isdir(home):
        raise OpError("Нет домашнего каталога %s" % home)
    skip = list(PROFILE_SKIP) if options.get("skip_cache", True) else []
    total = tree_size(home, skip)
    emit_progress(0, total)
    command = ["tar", "-C", home, "-cpf", "-", "--numeric-owner", "--xattrs", "--acls", "--sparse",
               "--warning=no-file-changed", "--warning=no-file-removed", "--warning=no-file-ignored"]
    command += ["--exclude=%s" % item for item in skip] + ["."]
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    errors = []

    def drain():
        for line in iter(process.stderr.readline, b""):
            errors.append(line.decode("utf-8", "replace").rstrip())
            del errors[:-5]

    reader = threading.Thread(target=drain, daemon=True)
    reader.start()
    out = sys.stdout.buffer
    packed = gzip.GzipFile(fileobj=out, mode="wb", compresslevel=3, mtime=0)
    done = 0
    beat = 0.0
    while True:
        chunk = os.read(process.stdout.fileno(), 1 << 16)
        if not chunk:
            break
        packed.write(chunk)
        done += len(chunk)
        if time.time() - beat > 0.5:
            emit_progress(done, total)
            beat = time.time()
    packed.close()
    out.flush()
    code = process.wait()
    reader.join(2)
    # Код 1 у tar: файл изменился во время чтения (живой каталог) - архив пригоден.
    if code not in (0, 1):
        raise OpError("tar завершился с кодом %d: %s" % (code, " ".join(errors[-3:])))
    emit_progress(max(done, total), max(done, total))
    return 0


def chown_tree(root, uid, gid):
    os.lchown(root, uid, gid)
    for folder, dirs, files in os.walk(root):
        for name in dirs + files:
            try:
                os.lchown(posixpath.join(folder, name), uid, gid)
            except OSError:
                pass


def profile_restore(options):
    """Развернуть архив из stdin в домашний каталог пользователя или в /etc/skel.

    replace - распаковка рядом и подмена каталога (прежний удаляется после успеха),
    merge - распаковка поверх: файлы архива заменяют одноимённые, остальные остаются.
    Пользователь в системе: logout - завершить его сеансы за компьютером (end_sessions),
    force - развернуть, не завершая; без них - отказ.
    """
    kind = options.get("kind")
    mode = options.get("mode")
    if kind not in ("user", "skel") or mode not in ("replace", "merge"):
        raise OpError("Неверные параметры развёртывания")
    ended, warnings = [], []
    if kind == "user":
        user = find_user(str(options.get("user") or ""))
        if user["logged_in"] and options.get("logout"):
            ended, warnings = end_sessions([user["name"]])
            user = find_user(user["name"])
        if user["logged_in"] and not options.get("force"):
            if ended:
                raise OpError("Сеанс пользователя %s завершён, но остался его сеанс SSH: папка не развёрнута"
                              % user["name"])
            raise OpError("Пользователь %s вошёл в систему: завершите его сеанс" % user["name"])
        dest, uid, gid = user["home"], user["uid"], user["gid"]
    else:
        dest, uid, gid = "/etc/skel", 0, 0
    dest = dest.rstrip("/")
    staging = None
    if mode == "replace" or not os.path.isdir(dest):
        staging = dest + ".dno-new"
        if os.path.lexists(staging):
            shutil.rmtree(staging)
        os.mkdir(staging, 0o700)
    work = staging or dest
    try:
        process = subprocess.Popen(["tar", "-xpf", "-", "--no-same-owner", "--xattrs", "--acls", "-C", work],
                                   stdin=subprocess.PIPE, stderr=subprocess.PIPE)
        errors = []

        def drain():
            for line in iter(process.stderr.readline, b""):
                errors.append(line.decode("utf-8", "replace").rstrip())
                del errors[:-5]

        reader = threading.Thread(target=drain, daemon=True)
        reader.start()
        unpack = zlib.decompressobj(16 + zlib.MAX_WBITS)
        source = sys.stdin.buffer
        piped = True
        try:
            # stdin читается до конца и после выхода tar: иначе ядро не допишет поток,
            # а проверка целостности архива не увидит его конец.
            while True:
                chunk = source.read(1 << 16)
                if not chunk:
                    break
                data = unpack.decompress(chunk) if not unpack.eof else b""
                if piped and data:
                    try:
                        process.stdin.write(data)
                    except BrokenPipeError:
                        piped = False
            if piped and not unpack.eof:
                process.stdin.write(unpack.flush())
        except zlib.error:
            raise OpError("Архив повреждён")
        except BrokenPipeError:
            pass
        finally:
            try:
                process.stdin.close()
            except OSError:
                pass
        code = process.wait()
        reader.join(2)
        # stdin прочитан до конца, поэтому незавершённый gzip - оборванный архив, а не сбой tar.
        if not unpack.eof:
            raise OpError("Архив неполный (оборван при сохранении или передаче): сохраните папку заново")
        if code != 0:
            raise OpError("tar завершился с кодом %d: %s" % (code, " ".join(errors[-3:])))
        chown_tree(work, uid, gid)
        if staging:
            old = None
            if os.path.lexists(dest):
                old = dest + ".dno-old"
                if os.path.lexists(old):
                    shutil.rmtree(old)
                os.rename(dest, old)
            os.rename(staging, dest)
            staging = None
            if old:
                shutil.rmtree(old, ignore_errors=True)
    finally:
        if staging and os.path.lexists(staging):
            shutil.rmtree(staging, ignore_errors=True)
    return {"dest": dest, "mode": mode, "ended": ended, "warnings": warnings}


def options_arg(value):
    try:
        data = json.loads(base64.b64decode(value).decode("utf-8"))
    except ValueError:
        raise OpError("Неверные параметры")
    if not isinstance(data, dict):
        raise OpError("Неверные параметры")
    return data


# --- Команды -------------------------------------------------------------------------------


def validate_op(op):
    if not isinstance(op, dict) or op.get("action") not in ACTIONS:
        raise OpError("Неверная операция")
    if not ID_RE.match(str(op.get("op") or "")):
        raise OpError("Неверный номер операции")
    items = op.get("items")
    if not isinstance(items, list) or not items:
        raise OpError("Нет целей операции")
    for item in items:
        if not isinstance(item, dict) or item.get("target") not in dict(TARGETS):
            raise OpError("Неверная цель операции")
        if op["action"] != "create" and not ID_RE.match(str(item.get("snapshot") or "")):
            raise OpError("Не выбран снимок")
    return op


def start(payload, source):
    op = validate_op(json.loads(base64.b64decode(payload).decode("utf-8")))
    os.makedirs(RUN_DIR, 0o755, exist_ok=True)
    os.chmod(RUN_DIR, 0o755)
    if lock_held():
        active = active_operation() or {}
        raise OpError("На хосте уже идёт операция со снимками%s" % (
            " (%s)" % active["phase"] if active.get("phase") else ""))
    script = posixpath.join(RUN_DIR, "dno-snapshots.py")
    if source:
        with open(script + ".tmp", "w", encoding="utf-8") as handle:
            handle.write(source)
        os.chmod(script + ".tmp", 0o600)
        os.replace(script + ".tmp", script)
    elif not os.path.isfile(script):
        raise OpError("Нет текста скрипта")
    op_file = posixpath.join(RUN_DIR, "%s.op.json" % op["op"])
    write_json(op_file, op, 0o600)
    now = time.time()
    write_json(posixpath.join(RUN_DIR, "%s.json" % op["op"]), {
        "op": op["op"], "action": op["action"], "state": "queued", "phase": "В очереди", "percent": 0.0,
        "item": 0, "items": len(op["items"]), "target": "", "cancellable": True, "error": "", "results": [],
        "warnings": [], "started": now, "updated": now, "finished": 0})
    command = [sys.executable or "python3", "-I", script, "run", op_file]
    if shutil.which("systemd-run"):
        run(["systemd-run", "--unit", "dno-snapshot-%s" % op["op"], "--collect", "--quiet",
             "-p", "KillMode=mixed"] + command, timeout=60)
    else:
        subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
    return {"op": op["op"], "status": posixpath.join(RUN_DIR, "%s.json" % op["op"]), "boot_id": boot_id()}


def run_op(op_file):
    op = validate_op(read_json(op_file) or {})
    try:
        os.unlink(op_file)
    except OSError:
        pass
    return Operation(op).execute()


def reply(data, code=0):
    sys.stdout.write(MARK + json.dumps(data, ensure_ascii=False) + "\n")
    sys.stdout.flush()
    return code


def main(argv, source=""):
    if os.geteuid() != 0:
        return reply({"error": "Нужны права root"}, 1)
    try:
        if argv[:1] == ["scan"]:
            return reply(scan())
        if argv[:1] == ["start"] and len(argv) == 2:
            return reply(start(argv[1], source))
        if argv[:1] == ["run"] and len(argv) == 2:
            return run_op(argv[1])
        if argv[:1] == ["users"]:
            return reply({"users": list_users(active=active_uids())})
        if argv[:1] == ["profile-backup"] and len(argv) == 3:
            try:
                return profile_backup(argv[1], options_arg(argv[2]))
            except OpError as error:
                sys.stderr.write(ERROR_MARK + str(error) + "\n")
                sys.stderr.flush()
                return 1
        if argv[:1] == ["profile-restore"] and len(argv) == 2:
            return reply(profile_restore(options_arg(argv[1])))
        return reply({"error": "Неизвестная команда"}, 2)
    except OpError as error:
        return reply({"error": str(error)}, 1)
    except Exception as error:  # noqa: BLE001 - причина уходит ядру одной строкой
        return reply({"error": "%s: %s" % (type(error).__name__, error)}, 1)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:], globals().get("SOURCE", "")))
