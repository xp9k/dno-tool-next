"""Клонирование разделов: скрипт хоста (источник и цели).

Выполняется на хосте от root, только стандартная библиотека (Python 3.8+). Короткие команды
ядро передаёт текстом через stdin ("python3 -I -c <загрузчик> <команда>"), потоковые запускают
установленный файл /run/dno-tool/clone/dno-clone.py (stdin или stdout заняты данными).
Ответ - одна строка "DNOCLONE|<json>", в stderr - строки хода "DNOCLONE-PROGRESS|готово|всего",
этапа "DNOCLONE-PHASE|текст" и ошибки "DNOCLONE-ERROR|текст".

Команды:
- inspect - диски, таблицы разделов, свободные области, разделы с занятостью и доступностью;
- lease <op> <секунд> / unlease <op> - замок хоста на время операции;
- prepare <json> - шаги цели: новая таблица GPT, сжатие btrfs на лету, сжатие ext2/3/4 без
  перезагрузки, создание и замена разделов, файловые системы (dry_run - только список команд);
- send <json> - поток раздела источника в stdout (со сжатием): tar, а btrfs с подтомами при
  format=send - кадры (tar верхнего тома и "btrfs send" каждого подтома, см. FrameWriter); раздел
  с ФС, которую скрипт не разбирает (ntfs, LUKS, без ФС), идёт образом целиком;
- receive <json> - приём потока в новую ФС цели (образ - прямо в раздел), правка fstab внутри
  копии и UUID в настройках загрузчика копии раздела EFI; merge - файлы дописываются в
  существующую ФС раздела без очистки (совпадающие заменяются, остальное остаётся);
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
- screen-on <json> / screen-off <json> - ход операции на экране цели: отдельная текстовая консоль
  (этапы, приём, ошибки), в конце итог и возврат к прежней консоли через несколько секунд;
- reboot - перезагрузить хост через несколько секунд (ответ уходит раньше);
- boot-id - номер текущей загрузки;
- part-apply, part-mount, part-unmount - операции редактора разделов;
- efi-inspect - записи загрузки EFI (Boot####, BootOrder) и файлы разделов EFI;
- efi-apply <json> - шаги изменения записей загрузки (efibootmgr);
- agent-support <json> - можно ли перевести хост в режим обслуживания (агент в памяти) и каким способом;
- agent-prepare <json> - образ агента (dracut хоста) и подготовка входа: kexec или одноразовый пункт GRUB;
- agent-enter <json> - вход в агент через несколько секунд (ответ уходит раньше);
- agent-status - запущен ли агент (отметка, номер загрузки); agent-leave - из агента в систему;
- agent-cleanup <json> - после возврата в систему убрать образ, пункт GRUB, загруженное ядро kexec;
- install-support <json> - можно ли загрузить установщик с образа ISO (сеть, GRUB, место в /boot);
- install-write <json> - образ ISO из stdin целиком в раздел (сверка SHA-256 и blkid в ответе);
- install-boot <json> - ядро и initrd установщика с раздела образа в /boot и одноразовый пункт GRUB;
- install-images <json> - разделы ISO 9660 хоста (образы, записанные раньше): настройки загрузчика и файлы;
- install-cleanup <json> - убрать пункт установщика и его файлы в /boot.

Смонтированные разделы не изменяются, кроме сжатия btrfs на лету и раздела, который отключается
на лету (точки не из LIVE_BLOCKED): сеансы пользователей, их службы и программы, которые в нём
работают, завершаются; сеанс самого скрипта (SSH ядра) и его предки не трогаются.
"""

import base64
import hashlib
import json
import os
import posixpath
import re
import shutil
import signal
import stat as statmod
import struct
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
LIVE_BLOCKED = ("/", "/usr", "/var", "/tmp")
# Точки, которые не заменяются и с перезагрузкой: корень, /usr (его монтирует initramfs), загрузчик.
REBOOT_BLOCKED = ("/", "/usr")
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
    "data": "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
}
DOS_TYPES = {"linux": "83", "swap": "82", "efi": "ef", "fat": "c", "data": "7"}
EXT = ("ext2", "ext3", "ext4")
# Завершение того, что работает на отключаемой точке: ожидание сеансов и процессов, секунд.
SESSION_WAIT = 10
KILL_GRACE = 5
USER_STOP_WAIT = 20
# Резервная копия заменяемого раздела образом (раздел EFI, /boot и другие небольшие) до очистки:
# при сбое до конца переноса раздел возвращается как был. Каталог - на корневой ФС (её не заменяют).
BACKUP_DIR = "/root/.dno-clone-backup"
BACKUP_MAX = 2 * 1024 * MIB
BACKUP_RESERVE = 512 * MIB
# Настройки загрузчика в копии раздела EFI, где UUID разделов источника меняются на разделы цели.
BOOT_CONFIGS = (".cfg", ".conf")
# Консоль для хода на экране цели: за пределами консолей входа logind (NAutoVTs=6) и обычных
# мест графики (1, 2, 7), поэтому getty её не занимает; ioctl консолей Linux.
SCREEN_VT = 9
SCREEN_STEP = 5.0
VT_GETSTATE = 0x5603
VT_ACTIVATE = 0x5606
VCONSOLE_SETUP = ("/usr/lib/systemd/systemd-vconsole-setup", "/lib/systemd/systemd-vconsole-setup")
# Каталоги живого корня, содержимое которых не копируется.
LIVE_EXCLUDES = ("./proc/*", "./sys/*", "./dev/*", "./run/*", "./tmp/*")
ALWAYS_EXCLUDES = ("./.dno-clone-*", "./.dno-snapshots", "./lost+found/*")
SKIP_SUBVOLS = (".snapshots", ".dno-snapshots")
# Параметр сжатия btrfs, который переносится на копию (монтирование цели и fstab).
COMPRESS_RE = re.compile(r"^compress(-force)?(=[a-z0-9:]{1,16})?$")
# Кадры потока btrfs: тип (H - описание элемента, D - данные, E - конец элемента, Z - конец потока)
# и длина; элементы - "tar" верхнего тома и "send" подтомов.
FRAME_HEAD = struct.Struct(">cI")
FRAME_MAX = 1024 * 1024
NAME_RE = re.compile(r"^[0-9A-Za-z_.-]{1,64}$")
REASONS = {
    "LVM2_member": "Физический том LVM",
    "linux_raid_member": "Участник программного RAID",
}


class OpError(Exception):
    """Ошибка операции с понятным текстом для окна."""


# --- Общие помощники ------------------------------------------------------------------------


def read_text(path, default="") -> str:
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


def run(command, timeout=600, check=True, stdin=None, env=None) -> subprocess.CompletedProcess:
    """Команда без оболочки; ошибка - OpError с концом вывода. Без env - локаль C (разбор вывода)."""
    env = env or dict(os.environ, LC_ALL="C", LANG="C")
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
    # Ядро могло отключиться: операция на хосте доходит до конца, а не обрывается на записи хода.
    try:
        sys.stderr.write(mark + text.replace("\n", " ") + "\n")
        sys.stderr.flush()
    except (OSError, ValueError):
        pass
    if mark == PHASE_MARK:
        screen_write(text)
    elif mark == ERROR_MARK:
        screen_write("Ошибка: " + text)


# --- Ход на экране цели -----------------------------------------------------------------------

# Консоль, куда пишется ход этой команды (screen-on операции был), иначе пусто.
SCREEN = {"tty": "", "vt": 0}


def screen_file(op):
    return posixpath.join(RUN_DIR, "screen-%s.json" % check_op(op))


def screen_attach(op):
    """Если для операции включён показ на экране, этапы команды пишутся и туда."""
    if not isinstance(op, str) or not OP_RE.match(op):
        return
    data = read_json(screen_file(op)) or {}
    tty = data.get("tty")
    if isinstance(tty, str) and re.match(r"^/dev/tty[0-9]+$", tty):
        SCREEN["tty"] = tty
        SCREEN["vt"] = as_int(data.get("vt"))


def screen_write(text, stamp=True):
    tty = SCREEN["tty"]
    if not tty:
        return
    line = ("[%s] " % time.strftime("%H:%M:%S") if stamp else "") + text
    number = SCREEN.get("vt") or 0
    if number and vt_active() not in (0, number):
        # Экран забрали (экран входа запустился заново после завершения сеанса): консоль хода снова впереди.
        vt_switch(number, 0)
    try:
        with open(tty, "a", encoding="utf-8", errors="replace", newline="") as out:
            out.write(line.replace("\n", "\r\n") + "\r\n")
    except OSError:
        pass


class ScreenMeter:
    """Принятый объём на экране цели не чаще раза в SCREEN_STEP секунд."""

    def __init__(self, title, total=0):
        self.title = title
        self.total = total
        self.started = time.time()
        self.shown = self.started

    def tick(self, done, final=False):
        now = time.time()
        if not SCREEN["tty"] or (not final and now - self.shown < SCREEN_STEP):
            return
        self.shown = now
        rate = done / max(0.001, now - self.started) / MIB
        text = "%s: %d МиБ" % (self.title, done // MIB)
        if self.total:
            text += " из %d МиБ (%d%%)" % (self.total // MIB, min(100, done * 100 // max(1, self.total)))
        screen_write(text + ", %.1f МиБ/с" % rate)


def vt_active():
    import fcntl

    try:
        fd = os.open("/dev/tty0", os.O_RDWR | os.O_NOCTTY)
    except OSError:
        return 0
    try:
        data = fcntl.ioctl(fd, VT_GETSTATE, b"\0" * 6)
        return struct.unpack("HHH", data)[0]
    except OSError:
        return 0
    finally:
        os.close(fd)


def vt_switch(number, wait=5.0):
    """Переключить экран на консоль number; ожидание без блокировки (графика может не отпустить)."""
    import fcntl

    try:
        fd = os.open("/dev/tty0", os.O_RDWR | os.O_NOCTTY)
    except OSError:
        return False
    try:
        fcntl.ioctl(fd, VT_ACTIVATE, number)
    except OSError:
        return False
    finally:
        os.close(fd)
    deadline = time.time() + wait
    while time.time() < deadline:
        if vt_active() == number:
            return True
        time.sleep(0.2)
    return vt_active() == number


def graphic_vt(preferred=0):
    """Консоль графического сеанса seat0: preferred, если он там жив, иначе сеанс пользователя или экран входа."""
    found = []
    for sid in session_ids() or []:
        result = loginctl("show-session", sid, "--property=VTNr", "--property=Type", "--property=Class",
                          "--property=State", "--property=Seat")
        values = dict(line.split("=", 1) for line in (result.stdout or "").splitlines() if "=" in line)
        number = as_int(values.get("VTNr"))
        if number <= 0 or values.get("Seat") != "seat0" or values.get("Type") not in ("x11", "wayland", "mir"):
            continue
        if values.get("State") not in ("active", "online"):
            continue
        found.append((number != preferred, not values.get("Class", "").startswith("user"), number))
    return min(found)[2] if found else 0


def system_locale_env():
    """Окружение с локалью системы (/etc/locale.conf), иначе C.UTF-8: для программ, которые по ней выбирают UTF-8."""
    env = {key: value for key, value in os.environ.items() if not key.startswith("LC_") and key != "LANG"}
    lang = ""
    for path in ("/etc/locale.conf", "/etc/default/locale", "/etc/sysconfig/i18n"):
        try:
            with open(path, encoding="utf-8", errors="replace") as handle:
                for line in handle:
                    key, _, value = line.strip().partition("=")
                    if key == "LANG" and value:
                        lang = value.strip().strip("\"'")
        except OSError:
            continue
        if lang:
            break
    if "utf" not in lang.lower().replace("-", ""):
        lang = "C.UTF-8"
    env["LANG"] = lang
    return env


def vconsole_setup(tty):
    """Шрифт и раскладка системы (кириллица) для консоли tty, вывод в UTF-8.

    systemd-vconsole-setup включает или выключает UTF-8 консоли по своей локали; с локалью C он переводил
    консоль хода (и умолчание всех консолей ядра) в 8-битный режим, и кириллица на экране цели была кашей.
    """
    flag = "/sys/module/vt/parameters/default_utf8"
    saved = read_text(flag).strip() if os.path.exists(flag) else ""
    for path in VCONSOLE_SETUP:
        if os.path.exists(path):
            run([path, tty], timeout=30, check=False, env=system_locale_env())
            break
    if saved and read_text(flag).strip() != saved:
        try:
            with open(flag, "w") as handle:
                handle.write(saved)
        except OSError:
            pass
    try:
        with open(tty, "w", encoding="utf-8", errors="replace") as out:
            # ESC % G - вывод консоли в UTF-8 независимо от того, что решила программа настройки.
            out.write("\033%G")
    except OSError:
        pass


def screen_on(params):
    """Показ хода на экране: своя консоль, шапка, этапы команд операции пишутся туда."""
    op = check_op(params.get("op"))
    previous = vt_active()
    if not previous:
        return {"vt": 0, "note": "У цели нет текстовой консоли: ход на экране не показывается"}
    number = SCREEN_VT + 1 if previous == SCREEN_VT else SCREEN_VT
    tty = "/dev/tty%d" % number
    if not vt_switch(number):
        vt_switch(previous, 2.0)
        return {"vt": 0, "note": "Экран цели не переключился на консоль %d: ход на экране не показывается" % number}
    vconsole_setup(tty)
    write_json(screen_file(op), {"tty": tty, "vt": number, "previous": previous})
    SCREEN["tty"] = tty
    SCREEN["vt"] = number
    source = str(params.get("source") or "")
    try:
        with open(tty, "w", encoding="utf-8", errors="replace") as out:
            # Очистка, без гашения экрана, курсор в начало.
            out.write("\033[2J\033[H\033[9;0]")
    except OSError:
        pass
    screen_write("=" * 60, stamp=False)
    screen_write("Клонирование разделов" + (" с %s" % source if source else ""), stamp=False)
    screen_write("Не выключайте компьютер до конца операции", stamp=False)
    screen_write("=" * 60, stamp=False)
    return {"vt": number, "previous": previous}


def screen_off(params):
    """Итог на экране и возврат к прежней консоли через params["delay"] секунд."""
    op = check_op(params.get("op"))
    path = screen_file(op)
    data = read_json(path) or {}
    if not data:
        return {"vt": 0}
    screen_attach(op)
    delay = max(0, min(600, as_int(params.get("delay"), 20)))
    screen_write(str(params.get("text") or "Готово"))
    SCREEN["vt"] = 0
    # Прежний сеанс мог завершиться: возврат туда, где графика сейчас (сеанс или экран входа).
    previous = graphic_vt(as_int(data.get("previous"))) or as_int(data.get("previous"))
    if previous and previous != as_int(data.get("vt")):
        screen_write("Экран вернётся через %d с" % delay)
        switch = [sys.executable or "python3", "-I", "-c",
                  "import fcntl,os;fd=os.open('/dev/tty0',os.O_RDWR|os.O_NOCTTY);fcntl.ioctl(fd,%d,%d)"
                  % (VT_ACTIVATE, previous)]
        unit = "dno-clone-screen-" + op
        started = which("systemd-run") and run(
            ["systemd-run", "--quiet", "--collect", "--unit=" + unit, "--on-active=%ds" % max(1, delay),
             "--timer-property=AccuracySec=1s"] + switch, timeout=30, check=False).returncode == 0
        if not started:
            # Без systemd: отдельный сеанс, который переживёт эту команду.
            subprocess.Popen(["sh", "-c", 'sleep "$0"; exec "$@"', str(delay)] + switch, start_new_session=True,
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        os.unlink(path)
    except OSError:
        pass
    return {"vt": as_int(data.get("vt")), "previous": previous}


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
    screen_attach(data.get("op"))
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
            # Параметры точки и параметры ФС (у btrfs там compress=...).
            "options": options + (parts[sep + 3].split(",") if len(parts) > sep + 3 else []),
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
        entries.append({"spec": parts[0], "file": _unescape(parts[1]), "vfstype": parts[2],
                        "options": parts[3] if len(parts) > 3 else "defaults"})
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
            "attrs": str(item.get("attrs") or ""),
            "bootable": bool(item.get("bootable")),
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


def fstab_entry(entries, part):
    """Строка fstab раздела или None."""
    for entry in entries:
        spec = entry["spec"]
        key, _, value = spec.partition("=")
        if key == "UUID" and value and value.lower() == part["uuid"].lower():
            return entry
        if key == "PARTUUID" and value and value.lower() == part["partuuid"]:
            return entry
        if key == "LABEL" and value and value == part["label"]:
            return entry
        if key == "PARTLABEL" and value and value == part["partlabel"]:
            return entry
        if spec == part["path"]:
            return entry
        if part["uuid"] and spec == "/dev/disk/by-uuid/" + part["uuid"]:
            return entry
        if part["partuuid"] and spec == "/dev/disk/by-partuuid/" + part["partuuid"]:
            return entry
    return None


def fstab_mount(entries, part):
    entry = fstab_entry(entries, part)
    return entry["file"] if entry else ""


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
    if fstype not in SUPPORTED:
        # ФС, которую скрипт не разбирает, копируется образом раздела целиком.
        if part["mountpoints"] and not part.get("mounted_ro"):
            return False, "Смонтирован на запись: ФС %s копируется образом только отключённой" % (
                fstype or "без имени"), "", warnings, False
        warnings.append("Копируется образом целиком (%s): нужен раздел цели не меньше исходного"
                        % ("файловая система не распознана" if not fstype else "ФС %s" % fstype))
        return True, "", "image", warnings, False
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
        if part.get("mounted_ro"):
            return "btrfs смонтирован только для чтения"
        return ""
    if fstype in EXT:
        if any(mount_blocked(t, LIVE_BLOCKED) for t in part["mountpoints"]):
            return "Сжатие ext с точкой %s - только при перезагрузке" % ", ".join(part["mountpoints"])
        return ""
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
            "first_usable": (table["firstlba"] * sector) if table and table.get("firstlba") else 0,
            "last_usable": ((table["lastlba"] + 1) * sector) if table and table.get("lastlba") else 0,
        }
        children = [by_path[path] for path in node["children"] if path in by_path]
        parts = [child for child in children if child["type"] == "part"]
        others = [child for child in children if child["type"] != "part"]
        # Чем занят диск целиком (для редактора разделов): ФС без таблицы, LVM, RAID, device-mapper.
        disk["fstype"] = node["fstype"] if table is None else ""
        disk["holders"] = sorted(set(child["path"] for child in others) | set(holders.get(node["path"], [])))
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
                "attrs": info.get("attrs", ""), "bootable": bool(info.get("bootable")),
            }
            part["fstab_mount"] = fstab_mount(entries, part)
            part["system"] = "/" in targets
            esp = part["parttype"] == ESP_GUID or ptype in ("ef", "0xef")
            # В агенте и DNO Recovery разделы системы не подключены: роль - по строке fstab установленной системы.
            points = targets or ([part["fstab_mount"]] if part["fstab_mount"] else [])
            part["role"] = ("system" if part["system"] or "/" in points else "swap" if part["fstype"] == "swap"
                            else "efi" if esp or "/boot/efi" in points else "boot" if "/boot" in points else "data")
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


def stale_fstab(fstab, nodes):
    """Строки fstab, чей источник (UUID, PARTUUID, метка) не найден ни у одного устройства lsblk:
    например UUID раздела, который пересоздал неудачный перенос."""
    known = {"UUID": set(), "PARTUUID": set(), "LABEL": set(), "PARTLABEL": set()}
    for node in nodes:
        for key, field in (("UUID", "uuid"), ("PARTUUID", "partuuid"), ("LABEL", "label"), ("PARTLABEL", "partlabel")):
            if node.get(field):
                known[key].add(str(node[field]).lower())
    folders = {"/dev/disk/by-uuid/": "UUID", "/dev/disk/by-partuuid/": "PARTUUID"}
    result = []
    for entry in parse_fstab(fstab):
        spec = entry["spec"]
        key, sep, value = spec.partition("=")
        kind = key.upper() if sep and key.upper() in known else ""
        if not kind:
            folder = next((f for f in folders if spec.startswith(f)), "")
            if not folder:
                continue
            kind, value = folders[folder], spec[len(folder):]
        value = value.strip('"').lower()
        if value and value not in known[kind]:
            result.append(dict(entry))
    return result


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


def parse_subvolume_ids(list_text):
    """Номера подтомов по выводу "btrfs subvolume list": {"256": "home", ...}."""
    ids = {}
    for line in list_text.splitlines():
        match = re.match(r"^ID\s+(\d+)\s.*?\spath\s+(.+)$", line.strip())
        if not match:
            continue
        path = match.group(2).strip()
        if path.startswith("<FS_TREE>/"):
            path = path[len("<FS_TREE>/"):]
        ids[match.group(1)] = path
    return ids


def compress_option(options):
    """Сжатие btrfs из параметров монтирования: "compress=zstd:3", "compress-force=lzo" или пусто."""
    found = ""
    for item in options or []:
        key, _, value = item.partition("=")
        if key in ("compress", "compress-force"):
            found = "" if value in ("no", "none", "false") else item
        elif key == "nocompress":
            found = ""
    return found if COMPRESS_RE.match(found) else ""


def btrfs_info(top, compress=""):
    """Подтома (пути и номера), подтом по умолчанию, только для чтения, пропущенные, сжатие."""
    listing = run(["btrfs", "subvolume", "list", top], timeout=120, check=False).stdout
    default = run(["btrfs", "subvolume", "get-default", top], timeout=60, check=False).stdout
    readonly = run(["btrfs", "subvolume", "list", "-r", top], timeout=120, check=False).stdout
    subvols, default_path, skipped = parse_subvolumes(listing, default)
    ids = parse_subvolume_ids(listing)
    ro = sorted(set(parse_subvolume_ids(readonly).values()) & set(subvols))
    return {"subvolumes": subvols, "default": default_path, "skipped": skipped, "ids": ids, "readonly": ro,
            "compress": compress}


def btrfs_compress(part, mounts, entries):
    """Сжатие btrfs раздела: из его монтирований, иначе из строки fstab."""
    for mount in mounts:
        found = compress_option(mount.get("options"))
        if found:
            return found
    entry = fstab_entry(entries, part)
    return compress_option((entry or {}).get("options", "").split(",")) if entry else ""


def tool_flags():
    names = ("tar", "zstd", "gzip", "pigz", "sfdisk", "partx", "resizepart", "wipefs", "blkid", "udevadm",
             "mkfs.ext2", "mkfs.ext3", "mkfs.ext4", "mkfs.xfs", "mkfs.btrfs", "mkfs.vfat", "mkswap",
             "btrfs", "ssh", "systemd-run", "findmnt", "swapon", "dracut", "e2fsck", "resize2fs", "systemctl",
             # Редактор разделов: ФС, метки, проверка и изменение размера.
             "mkfs.ntfs", "mkfs.exfat", "ntfsresize", "ntfslabel", "ntfsfix", "exfatlabel", "fsck.exfat",
             "xfs_growfs", "xfs_admin", "xfs_repair", "tune2fs", "e2label", "btrfstune", "fatlabel", "fsck.vfat",
             "swaplabel", "swapoff", "mount", "umount")
    tools = {name.replace(".", "_").replace("-", "_"): bool(which(name)) for name in names}
    if not tools["mkfs_vfat"] and which("mkfs.fat"):
        tools["mkfs_vfat"] = True
    if not tools["mkfs_ntfs"] and which("mkntfs"):
        tools["mkfs_ntfs"] = True
    if not tools["fsck_vfat"] and which("fsck.fat"):
        tools["fsck_vfat"] = True
    help_text = run(["tar", "--help"], timeout=30, check=False).stdout if tools["tar"] else ""
    tools["tar_xattrs"] = "--xattrs" in help_text
    tools["tar_acls"] = "--acls" in help_text
    sfdisk_help = run(["sfdisk", "--help"], timeout=30, check=False).stdout if tools["sfdisk"] else ""
    tools["sfdisk_no_tell"] = "--no-tell-kernel" in sfdisk_help
    tools["sfdisk_move"] = "--move-data" in sfdisk_help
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


def enrich(disks, mountinfo_text, fstab_text=""):
    """Занятость разделов, btrfs и временное монтирование несмонтированных ФС."""
    mounts = parse_mountinfo(mountinfo_text)
    entries = parse_fstab(fstab_text)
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
                            part["btrfs"] = btrfs_info(top, btrfs_compress(part, own, entries))
                    except OpError as error:
                        part["mount_error"] = str(error)
                continue
            try:
                options = ro_mount_options(fstype) + (",subvolid=5" if fstype == "btrfs" else "")
                with TempMount(part["path"], scratch, options, fstype) as path:
                    part["used"], part["avail"] = statvfs_usage(path)
                    if fstype == "btrfs":
                        part.update(btrfs_usage(path))
                        part["btrfs"] = btrfs_info(path, btrfs_compress(part, [], entries))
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
    # В агенте корень системы подключается только на время чтения fstab: в разметке он свободен.
    fstab = system_fstab_text()
    disks = build_inventory(nodes, tables, mountinfo, read_text("/proc/swaps"), fstab, holders)
    enrich(disks, mountinfo, fstab)
    annotate_users(disks)
    stale = stale_fstab(fstab, nodes)
    return {
        "fstab_mounts": [entry["file"] for entry in parse_fstab(fstab)],
        "fstab_stale": stale,
        "warnings": ["Строка /etc/fstab для %s ведёт на раздел, которого нет (%s)%s" % (
            e["file"], e["spec"], "" if "nofail" in e["options"].split(",") or "noauto" in e["options"].split(",")
            else ": без nofail загрузка остановится на нём") for e in stale],
        "boot_id": read_text("/proc/sys/kernel/random/boot_id").strip(),
        "hostname": read_text("/etc/hostname").strip() or os.uname()[1],
        "addresses": addresses(),
        "tools": tool_flags(),
        "sshd": sshd_info(),
        "busy": {"clone": lease_holder(), "snapshots": snapshots_busy()},
        "disks": disks,
        "stale_keys": cleanup_stale_keys(),
        "offline": offline_support(),
        "agent": agent_status()["agent"],
        "agent_support": agent_support({}),
        "identity": host_identity(),
    }


def host_identity(root=""):
    """Признаки машины, по которым ядро узнаёт её и в DNO Recovery: DMI product_uuid, machine-id системы
    (root - подключённый корень системы) и MAC сетевых карт."""
    macs = []
    if os.path.isdir("/sys/class/net"):
        for name in sorted(os.listdir("/sys/class/net")):
            base = posixpath.join("/sys/class/net", name)
            mac = read_text(posixpath.join(base, "address")).strip().lower()
            if os.path.exists(posixpath.join(base, "device")) and mac and mac != "00:00:00:00:00:00" and mac not in macs:
                macs.append(mac)
    product = read_text("/sys/class/dmi/id/product_uuid").strip().lower()
    if product in ("", "00000000-0000-0000-0000-000000000000", "ffffffff-ffff-ffff-ffff-ffffffffffff"):
        product = ""
    return {"product_uuid": product, "machine_id": read_text(posixpath.join(root or "/", "etc/machine-id")).strip(),
            "macs": macs}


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


def process_status(pid, key):
    for line in read_text("/proc/%d/status" % pid).splitlines():
        if line.startswith(key + ":"):
            parts = line.split()
            return as_int(parts[1], -1) if len(parts) > 1 else -1
    return -1


def ancestors():
    """Этот процесс, его предки (sudo, оболочка, sshd сеанса ядра) и init: их не завершать."""
    found = {1}
    pid = os.getpid()
    while pid > 1 and pid not in found:
        found.add(pid)
        pid = process_status(pid, "PPid")
    return found


def mount_holders(targets, keep=None):
    """Процессы с файлом, рабочим каталогом, программой или отображением в памяти внутри точек.

    Ответ: [{"pid", "name", "uid", "targets"}]; процессы из keep не считаются."""
    keep = keep if keep is not None else {os.getpid()}
    prefixes = [(target, target.rstrip("/") + "/") for target in targets]
    found = []
    try:
        names = os.listdir("/proc")
    except OSError:
        return found
    for name in names:
        if not name.isdigit() or int(name) in keep:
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
        for line in read_text(base + "/maps").splitlines():
            fields = line.split(None, 5)
            if len(fields) == 6 and fields[5].startswith("/"):
                paths.append(fields[5].strip())
        hit = sorted(set(target for target, prefix in prefixes for path in paths
                         if path == target or path.startswith(prefix)))
        if hit:
            found.append({"pid": int(name), "name": read_text(base + "/comm").strip() or "?",
                          "uid": process_status(int(name), "Uid"), "targets": hit})
    return found


def mount_users(target, limit=6):
    """Процессы внутри target словами: "имя (номер)"."""
    return ["%s (%d)" % (item["name"], item["pid"]) for item in mount_holders([target])[:limit]]


def run_soft(command, timeout):
    """Команда, чьё зависание или отсутствие не ошибка операции: код -1 вместо исключения."""
    try:
        return run(command, timeout=timeout, check=False)
    except OpError as error:
        return subprocess.CompletedProcess(command, -1, "", str(error))


def loginctl(*args):
    return run_soft(["loginctl"] + list(args) + ["--no-pager", "--no-ask-password"], 30)


def unit_state(unit):
    return (run_soft(["systemctl", "is-active", unit], 30).stdout or "").strip()


def stop_user_managers(uids, notes):
    """Остановить службы пользователей (user@uid) без блокировки: зависшее через USER_STOP_WAIT - SIGKILL.

    Остановка user@ ждёт все службы пользователя, и одна зависшая держала бы операцию минутами;
    оставшиеся процессы в точках потом всё равно завершает release_mounts.
    """
    units = {}
    for uid in uids:
        unit = "user@%d.service" % uid
        if unit_state(unit) in ("active", "activating", "reloading", "deactivating"):
            units[unit] = uid
            run_soft(["systemctl", "stop", "--no-block", unit], 30)
    if not units:
        return
    phase("Остановка служб пользователей")
    deadline = time.time() + USER_STOP_WAIT
    pending = list(units)
    while pending and time.time() < deadline:
        time.sleep(0.5)
        pending = [unit for unit in pending if unit_state(unit) in ("active", "activating", "reloading", "deactivating")]
    for unit in pending:
        run_soft(["systemctl", "kill", "--signal=SIGKILL", unit], 30)
    if pending:
        time.sleep(KILL_GRACE)
    notes.append("Остановлены службы пользователей: " + ", ".join(user_name(units[u]) for u in units)
                 + (" (принудительно: %s)" % ", ".join(user_name(units[u]) for u in pending) if pending else ""))


def session_ids():
    if not which("loginctl"):
        return None
    result = loginctl("list-sessions", "--no-legend")
    if result.returncode != 0:
        return None
    return [line.split()[0] for line in (result.stdout or "").splitlines() if line.split()]


def list_sessions():
    """Сеансы пользователей: id, имя, uid. None - logind недоступен."""
    ids = session_ids()
    if ids is None:
        return None
    sessions = []
    for sid in ids:
        result = loginctl("show-session", sid, "--property=Name", "--property=User", "--property=Class")
        if result.returncode != 0:
            continue
        values = dict(line.split("=", 1) for line in (result.stdout or "").splitlines() if "=" in line)
        if not values.get("Class", "").startswith("user") or not values.get("User", "").isdigit():
            continue
        sessions.append({"id": sid, "name": values.get("Name", ""), "uid": int(values["User"])})
    return sessions


def own_session():
    """Сеанс logind этого процесса (SSH ядра) или пустая строка."""
    for line in read_text("/proc/self/cgroup").splitlines():
        match = re.search(r"/session-([A-Za-z0-9_-]+)\.scope", line)
        if match:
            return match.group(1)
    return ""


def uid_min():
    for line in read_text("/etc/login.defs").splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0] == "UID_MIN" and parts[1].isdigit():
            return int(parts[1])
    return 1000


def user_name(uid):
    try:
        import pwd

        return pwd.getpwuid(uid).pw_name
    except (ImportError, KeyError):
        return str(uid)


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


def annotate_users(disks):
    """Кто работает на смонтированных разделах, которые можно отключить на лету (для плана)."""
    targets = {}
    for disk in disks:
        for part in disk["partitions"]:
            for target in part["mountpoints"]:
                if target.startswith("/") and not mount_blocked(target, LIVE_BLOCKED):
                    targets[target] = part
    if not targets:
        return
    low = uid_min()
    for holder in mount_holders(list(targets), ancestors()):
        for target in holder["targets"]:
            part = targets.get(target)
            if part is None:
                continue
            users = part.setdefault("users", [])
            if holder["name"] not in users:
                users.append(holder["name"])
            if holder["uid"] >= low:
                name = user_name(holder["uid"])
                sessions = part.setdefault("sessions", [])
                if name not in sessions:
                    sessions.append(name)
    for part in targets.values():
        part.get("users", []).sort()
        part.get("sessions", []).sort()


def signal_pids(pids, signum):
    for pid in pids:
        try:
            os.kill(pid, signum)
        except OSError:
            pass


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
    if not which("nmcli"):
        return None
    peer = agent_peer()
    route = (ip_json(["route", "get", peer]) if peer else []) or ip_json(["route", "show", "default"])
    dev = str(route[0].get("dev") or "") if route else ""
    if not dev or not re.match(r"^[0-9A-Za-z._@:-]{1,32}$", dev):
        return None
    result = run_soft(["nmcli", "-g", "GENERAL.CON-UUID", "device", "show", dev], 30)
    uuid = (result.stdout or "").strip()
    if result.returncode != 0 or not re.match(r"^[0-9A-Fa-f-]{8,64}$", uuid):
        return None
    result = run_soft(["nmcli", "-g", "connection.id,connection.permissions", "connection", "show", "uuid", uuid], 30)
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


def network_guard(ending):
    """Отказ до завершения сеансов, если связь с хостом держится на подключении этих пользователей.

    ending - имена пользователей, чьи сеансы будут завершены. Подключение остаётся, пока у одного из
    его пользователей есть сеанс, который не завершается.
    """
    net = network_owners()
    if not net:
        return
    hit = [name for name in net["users"] if name in ending]
    if not hit:
        return
    logged = set(user_name(item["uid"]) for item in list_sessions() or [])
    if any(name in logged and name not in ending for name in net["users"]):
        return
    raise OpError(network_text(net, hit))


def network_text(net, users):
    who = ("пользователю " if len(users) == 1 else "пользователям ") + ", ".join(users)
    return ("Связь с хостом идёт через сетевое подключение «%s» (%s), разрешённое только %s: при завершении сеанса "
            "NetworkManager отключит его, и хост пропадёт из сети посреди операции. Сделайте подключение доступным "
            "всем пользователям (в его параметрах: «Все пользователи могут подключаться к этой сети», пароль "
            "хранить для всех) или подключите хост проводом" % (net["name"], net["dev"], who))


def release_mounts(targets, notes):
    """Завершить всё, что работает внутри точек: сеансы пользователей, их службы, процессы.

    Сеанс этого процесса (SSH ядра), его предки и init не трогаются. Ответ - процессы, которые
    не завершились ("имя (номер)"); пусто - точки свободны.
    """
    keep = ancestors()
    holders = mount_holders(targets, keep)
    if not holders:
        return []
    low = uid_min()
    uids = sorted(set(item["uid"] for item in holders if item["uid"] >= low))
    own = own_session()
    sessions = [item for item in list_sessions() or [] if item["uid"] in uids and item["id"] != own]
    # Ничего не завершено, пока не ясно, что связь с хостом переживёт выход этих пользователей.
    network_guard(set(user_name(uid) for uid in uids))
    if sessions:
        phase("Завершение сеансов пользователей")
        for item in sessions:
            loginctl("terminate-session", item["id"])
        pending = wait_sessions([item["id"] for item in sessions], SESSION_WAIT)
        for sid in pending:
            loginctl("kill-session", sid, "--signal=SIGKILL")
        if pending:
            wait_sessions(pending, KILL_GRACE)
        notes.append("Завершены сеансы пользователей: " + ", ".join(sorted(set(i["name"] for i in sessions))))
    stop_user_managers(uids, notes)
    holders = mount_holders(targets, keep)
    if holders:
        phase("Завершение программ на %s" % ", ".join(targets))
        names = sorted(set(item["name"] for item in holders))
        signal_pids([item["pid"] for item in holders], signal.SIGTERM)
        deadline = time.time() + KILL_GRACE
        while holders and time.time() < deadline:
            time.sleep(0.5)
            holders = mount_holders(targets, keep)
        if holders:
            signal_pids([item["pid"] for item in holders], signal.SIGKILL)
            time.sleep(1.0)
        notes.append("Завершены программы: " + ", ".join(names[:12]) + (" и другие" if len(names) > 12 else ""))
    return ["%s (%d)" % (item["name"], item["pid"]) for item in mount_holders(targets, keep)[:6]]


def unmount_live(device, planned, dry, ctx=None):
    """Отключить смонтированный раздел цели; ответ - команды.

    Отказ, если точка нужна системе или монтирования не совпали с планом. Всё, что работает
    внутри точек (сеансы пользователей, их службы, программы), завершается. Вложенные монтирования
    (например /boot/efi внутри /boot) отключаются первыми и попадают в ctx["remount"]: их
    подключают обратно после переноса.
    """
    ctx = ctx if ctx is not None else {"notes": [], "remount": []}
    mounts = parse_mountinfo(read_text("/proc/self/mountinfo"))
    own = mounts_of(mounts, device, node_majmin(device))
    targets = sorted(set(m["target"] for m in own), key=lambda t: (-t.count("/"), t))
    inner = []
    for target in targets:
        if mount_blocked(target, LIVE_BLOCKED):
            raise OpError("%s смонтирован в %s: эту точку нельзя отключить на лету" % (device, target))
        if target not in planned:
            raise OpError("%s смонтирован в %s, а при анализе этого не было: повторите анализ" % (device, target))
        for mount in mounts:
            point = mount["target"]
            if point.startswith(target.rstrip("/") + "/") and mount not in own and point not in inner:
                if mount_blocked(point, LIVE_BLOCKED):
                    raise OpError("Внутри %s смонтирован %s: эту точку нельзя отключить на лету" % (target, point))
                inner.append(point)
    every = sorted(inner, key=lambda t: (-t.count("/"), t)) + targets
    commands = []
    if targets:
        commands.append("завершить сеансы, службы пользователей и программы в %s" % ", ".join(every))
    commands += ["umount %s" % t for t in every]
    if dry or not targets:
        return commands
    left = release_mounts(every, ctx["notes"])
    if left:
        raise OpError("Раздел %s (%s) занят, программы не завершились: %s" % (device, ", ".join(targets), ", ".join(left)))
    done = []
    for target in every:
        phase("Отключение %s" % target)
        result = run(["umount", target], timeout=120, check=False)
        if result.returncode != 0:
            # Пока завершались программы, точку могли занять снова (вход пользователя): ещё попытка.
            release_mounts([target], ctx["notes"])
            result = run(["umount", target], timeout=120, check=False)
        if result.returncode != 0:
            remount_points(list(reversed(done)), device)
            text = (result.stderr or result.stdout or "").strip().splitlines()
            raise OpError("Не удалось отключить %s: %s" % (target, text[-1] if text else "ошибка umount"))
        done.append(target)
    for point in sorted(inner, key=lambda t: (t.count("/"), t)):
        if point not in ctx["remount"]:
            ctx["remount"].append(point)
    ctx.setdefault("unmounted", []).append({"device": device, "points": targets, "inner": inner})
    settle()
    return commands


def remount_points(points, device=""):
    """Подключить точки обратно (по fstab, иначе устройство device); ответ - предупреждения."""
    warnings = []
    mounted = mounted_targets()
    for point in points:
        if point in mounted:
            continue
        result = run(["mount", point], timeout=300, check=False)
        if result.returncode != 0 and device:
            result = run(["mount", device, point], timeout=300, check=False)
        if result.returncode != 0:
            text = (result.stderr or result.stdout or "").strip().splitlines()
            warnings.append("Не удалось подключить %s: %s" % (point, text[-1] if text else "ошибка mount"))
        else:
            mounted.add(point)
    return warnings


def mount_of_device(path):
    for mount in mounts_of(parse_mountinfo(read_text("/proc/self/mountinfo")), path, node_majmin(path)):
        if not mount["ro"]:
            return mount["target"]
    return ""


def safe_label(value, limit, upper=False):
    text = re.sub(r"[^\w .@+-]", "", str(value or ""), flags=re.UNICODE)[:limit]
    return text.upper() if upper else text


# UUID файловой системы Linux (ext, xfs, btrfs, swap, LUKS); у vfat - номер тома XXXX-XXXX.
UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")


def mkfs_command(device, fstype, label, size, swap=False, uuid=""):
    """uuid - прежний UUID заменяемого раздела: на него ссылается fstab цели, новая ФС получает его же
    (если формат подходит к ФС), и fstab остаётся верным даже после неудачного переноса."""
    keep = uuid if UUID_RE.match(uuid or "") else ""
    if swap:
        return ["mkswap"] + (["-U", keep] if keep else []) + (["-L", safe_label(label, 15)] if label else []) + [device]
    if fstype in ("ext2", "ext3", "ext4"):
        return (["mkfs." + fstype, "-F", "-q"] + (["-U", keep] if keep else [])
                + (["-L", safe_label(label, 16)] if label else []) + [device])
    if fstype == "xfs":
        return (["mkfs.xfs", "-f", "-q"] + (["-m", "uuid=" + keep] if keep else [])
                + (["-L", safe_label(label, 12)] if label else []) + [device])
    if fstype == "btrfs":
        return (["mkfs.btrfs", "-f", "-q"] + (["-U", keep] if keep else [])
                + (["-L", safe_label(label, 255)] if label else []) + [device])
    if fstype == "vfat":
        bits = "32" if size >= 64 * MIB else "16"
        tool = "mkfs.fat" if which("mkfs.fat") and not which("mkfs.vfat") else "mkfs.vfat"
        # Номер тома прежнего раздела EFI: на него ссылаются fstab цели и настройки загрузчика.
        serial = ["-i", uuid.replace("-", "")] if re.match(r"^[0-9A-Fa-f]{4}-?[0-9A-Fa-f]{4}$", uuid or "") else []
        return [tool, "-F", bits] + serial + (["-n", safe_label(label, 11, True)] if label else []) + [device]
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


# Смена UUID готовой ФС (после приёма образа раздела): команды по типу из blkid.
SET_UUID = {
    "ext2": [["tune2fs", "-U", "{uuid}", "{device}"]],
    "ext3": [["tune2fs", "-U", "{uuid}", "{device}"]],
    "ext4": [["tune2fs", "-U", "{uuid}", "{device}"]],
    "xfs": [["xfs_admin", "-U", "{uuid}", "{device}"]],
    "btrfs": [["btrfstune", "-f", "-U", "{uuid}", "{device}"]],
    "swap": [["swaplabel", "-U", "{uuid}", "{device}"]],
    "crypto_LUKS": [["cryptsetup", "luksUUID", "-q", "--uuid", "{uuid}", "{device}"]],
}


def set_fs_uuid(device, uuid):
    """Вернуть разделу после образа прежний UUID цели (на него ссылается её fstab). Ответ - предупреждение
    или пустая строка; без смены строка fstab цели получит новый UUID при правке."""
    info = blkid(device)
    fstype, current = info.get("fstype") or "", info.get("uuid") or ""
    if not uuid or not UUID_RE.match(uuid) or current.lower() == uuid.lower() or fstype not in SET_UUID:
        return ""
    commands = SET_UUID[fstype]
    if not all(which(command[0]) for command in commands):
        return "%s: нет %s, UUID раздела новый" % (device, commands[0][0])
    if fstype.startswith("ext"):
        # tune2fs меняет UUID только у проверенной ФС.
        result = run(["e2fsck", "-f", "-p", device], timeout=3600, check=False)
        if result.returncode >= 4:
            return "%s: e2fsck перед сменой UUID завершился с кодом %d, UUID раздела новый" % (device, result.returncode)
    for command in commands:
        result = run([part.format(uuid=uuid, device=device) for part in command], timeout=3600, check=False)
        if result.returncode != 0:
            tail = (result.stderr or result.stdout or "").strip().splitlines()
            return "%s: прежний UUID не установлен (%s), UUID раздела новый" % (device, tail[-1] if tail else
                                                                                "код %d" % result.returncode)
    settle()
    return ""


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
    """Тип раздела: имя из GPT_TYPES/DOS_TYPES или "raw:<тип>" (тип раздела источника для копии образом)."""
    types = GPT_TYPES if table == "gpt" else DOS_TYPES
    if str(kind).startswith("raw:"):
        value = kind[4:]
        if table == "gpt" and re.match(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$", value):
            return value.upper()
        if table != "gpt" and re.match(r"^(0x)?[0-9A-Fa-f]{1,2}$", value):
            return value.lower().replace("0x", "")
        return types["linux"]
    return types.get(kind, types["linux"])


def partition_line(table, sector, start, size, kind, name, partuuid=""):
    """Строка sfdisk для нового раздела (start и size в байтах); partuuid - PARTUUID раздела GPT
    (раздел из образа получает PARTUUID раздела образа: на него может ссылаться загрузчик)."""
    line = "start=%d, size=%d, type=%s" % (start // sector, size // sector, part_type(table, kind))
    name = re.sub(r"[\"',\\]", "", str(name or ""))[:36]
    if table == "gpt" and name:
        line += ', name="%s"' % name
    if table == "gpt" and UUID_RE.match(str(partuuid or "")):
        line += ", uuid=%s" % str(partuuid).upper()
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
    ctx = {"notes": [], "remount": [], "op": op}
    try:
        if not dry:
            # Сначала освобождаются все заменяемые смонтированные разделы и только потом что-то стирается:
            # отказ освобождения (занятый /home) не должен застать уже очищенный раздел EFI.
            for step in steps:
                if step.get("do") == "replace" and step.get("unmount"):
                    unmount_live(step["device"], step["unmount"], False, ctx)
                    step["released"] = True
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
                commands += shrink_btrfs(step, no_tell, dry, ctx)
            elif kind == "shrink_ext":
                commands += shrink_ext(step, no_tell, dry, ctx)
            elif kind == "layout":
                commands += disk_layout(step, dry, ctx, rows)
            elif kind == "merge":
                # Файлы допишутся в существующую ФС: раздел не трогается, только проверяется.
                device = step["device"]
                commands.append("копирование файлов в %s (раздел не очищается)" % device)
                if not dry:
                    if not node_majmin(device):
                        raise OpError("Нет устройства %s" % device)
                    info = blkid(device)
                    if step.get("fstype") and info.get("fstype") and info["fstype"] != step["fstype"]:
                        raise OpError("Файловая система %s изменилась после анализа" % device)
                    info.update(created=False, merge=True, disk=step.get("disk") or "", number=0)
                    rows[step["key"]] = info
            elif kind in ("create", "replace"):
                device, cmds = make_partition(step, no_tell, dry, created, wiped, ctx)
                commands += cmds
                if is_true(step.get("image")):
                    # Образ пишется в раздел при приёме: файловой системы здесь нет.
                    commands.append("образ раздела источника -> %s" % (device or "<новый раздел>"))
                    if not dry:
                        info = blkid(device)
                        info.update(created=kind == "create", disk=step.get("disk") or "", image=True,
                                    number=next((n for d, n in created if partition_path(d, n) == device), 0))
                        rows[step["key"]] = info
                    continue
                swap = is_true(step.get("swap"))
                # fs_uuid - UUID раздела образа (восстановление), иначе прежний UUID заменяемого раздела.
                keep = step.get("fs_uuid") or ((step.get("old_uuid") or "") if is_true(step.get("keep_uuid")) else "")
                mk = mkfs_command(device or "<новый раздел>", step.get("fstype") or "", step.get("label") or "",
                                  as_int(step.get("size")), swap, keep)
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
            if ctx.get("layout_backup"):
                ctx["notes"].append(restore_layout(ctx["layout_backup"]))
            # Очищенные разделы с резервной копией возвращаются как были (и подключаются обратно).
            restored = set()
            for item in wiped:
                try:
                    if restore_partition(op, item["device"]):
                        restored.add(item["device"])
                        ctx["notes"].append("%s возвращён из резервной копии" % item["device"])
                except (OSError, OpError) as error:
                    screen_write("Ошибка возврата %s: %s" % (item["device"], error))
            wiped = [item for item in wiped if item["device"] not in restored]
            if wiped:
                # Очищенный раздел больше не смонтируется: без nofail загрузка цели ждала бы его.
                mark_fstab_failed(op, wiped)
            else:
                drop_backups(op)
            # Отключённые, но не тронутые разделы подключаются обратно.
            gone = set(item["device"] for item in wiped) | restored
            for item in reversed(ctx.get("unmounted") or []):
                if item["device"] not in gone:
                    remount_points(sorted(item["points"], key=lambda t: (t.count("/"), t)), item["device"])
                remount_points(sorted(item["inner"], key=lambda t: (t.count("/"), t)))
        raise
    return {"op": op, "rows": rows, "commands": commands, "dry_run": dry, "notes": ctx["notes"],
            "remount": ctx["remount"]}


DOS_TYPE_RE = re.compile(r"^(0x)?[0-9A-Fa-f]{1,2}$")
DOS_ID_RE = re.compile(r"^0x[0-9A-Fa-f]{8}$")


def layout_script(disk, table, sector, label_id, partitions):
    """Скрипт sfdisk всей таблицы: вид, идентификатор диска и разделы с номерами, местами, типами,
    PARTUUID и именами (start и size в байтах, кратны сектору)."""
    if table not in ("gpt", "dos"):
        raise OpError("Неизвестный вид таблицы разделов: %s" % table)
    lines = ["label: %s" % table]
    label_id = str(label_id or "")
    if (table == "gpt" and UUID_RE.match(label_id)) or (table == "dos" and DOS_ID_RE.match(label_id)):
        lines.append("label-id: %s" % (label_id.upper() if table == "gpt" else label_id.lower()))
    for item in sorted(partitions, key=lambda p: as_int(p.get("number"))):
        number, start, size = as_int(item.get("number")), as_int(item.get("start")), as_int(item.get("size"))
        if number < 1 or start <= 0 or size <= 0 or start % sector or size % sector:
            raise OpError("Раздел %d образа не ложится на секторы диска %s" % (number, disk))
        kind = str(item.get("type") or "")
        if table == "gpt" and not UUID_RE.match(kind) or table == "dos" and not DOS_TYPE_RE.match(kind):
            kind = "linux"
        else:
            kind = "raw:" + kind
        line = partition_line(table, sector, start, size, kind, item.get("name"), item.get("partuuid") or "")
        if table == "dos" and is_true(item.get("bootable")):
            line += ", bootable"
        lines.append("%s : %s" % (partition_path(disk, number), line))
    return "\n".join(lines) + "\n"


def disk_layout(step, dry, ctx, rows):
    """Весь диск заново (восстановление диска из образа): таблица разделов одной командой sfdisk, затем
    файловые системы и подкачка с UUID образа; разделы образов и пустые разделы только очищаются от
    подписей (образ пишется при приёме). Прежняя таблица сохраняется (sfdisk --dump) и при сбое
    разметки возвращается (restore_layout). Разделы диска не должны быть смонтированы."""
    disk = step["disk"]
    table = step.get("table") or "gpt"
    parts = [p for p in step.get("partitions") or [] if isinstance(p, dict)]
    if not parts:
        raise OpError("В образе нет разделов для %s" % disk)
    sector, current = sector_of(disk)
    script = layout_script(disk, table, sector, step.get("label_id"), parts)
    commands = ["sfdisk %s <<< '%s'" % (disk, script.strip().replace("\n", "; "))]
    for item in parts:
        device = partition_path(disk, as_int(item.get("number")))
        if not item.get("key") or is_true(item.get("image")):
            commands.append("wipefs -a %s" % device)
        else:
            commands.append(" ".join(mkfs_command(device, item.get("fstype") or "", item.get("label") or "",
                                                  as_int(item.get("size")), is_true(item.get("swap")),
                                                  item.get("fs_uuid") or "")))
    if not node_majmin(disk):
        raise OpError("Нет диска %s" % disk)
    busy = [device_busy(p["node"]) for p in (current or {}).get("partitions") or [] if p.get("node")]
    busy = [text for text in busy if text and not text.startswith("Нет устройства")]
    if sys_holders(disk):
        busy.append("Диск %s используется (device-mapper)" % disk)
    if busy:
        raise OpError("; ".join(busy))
    if dry:
        return commands
    if current:
        dump = run(["sfdisk", "--dump", disk], timeout=60).stdout
        directory = backup_dir(ctx["op"])
        os.makedirs(directory, 0o700, exist_ok=True)
        with open(posixpath.join(directory, "table-%s.sfdisk" % re.sub(r"[^0-9A-Za-z]", "_", disk)), "w") as handle:
            handle.write(dump)
        ctx["layout_backup"] = {"disk": disk, "dump": dump}
    else:
        ctx["layout_backup"] = {"disk": disk, "dump": ""}
    phase("Новая таблица разделов %s" % disk)
    with DiskLock(disk):
        run(["sfdisk", "--quiet", disk], stdin=script, timeout=120)
        run(["partx", "-u", disk], timeout=60, check=False)
    settle()
    for item in parts:
        number = as_int(item.get("number"))
        device = partition_path(disk, number)
        if not wait_node(device):
            run(["partx", "-a", "--nr", str(number), disk], timeout=60, check=False)
            settle()
            if not wait_node(device):
                raise OpError("Ядро не увидело новый раздел %s" % device)
        if not item.get("key") or is_true(item.get("image")):
            # Старые подписи на месте нового раздела: пустой раздел не должен выглядеть прежней ФС.
            run(["wipefs", "-a", device], timeout=120, check=False)
        else:
            phase("Файловая система на %s" % device)
            run(mkfs_command(device, item.get("fstype") or "", item.get("label") or "", as_int(item.get("size")),
                             is_true(item.get("swap")), item.get("fs_uuid") or ""), timeout=1800)
    settle()
    for item in parts:
        if not item.get("key"):
            continue
        number = as_int(item.get("number"))
        info = blkid(partition_path(disk, number))
        # Раздел не «создан» операцией: при сбое приёма он только очищается, таблица остаётся как в образе.
        info.update(created=False, disk=disk, number=number, image=is_true(item.get("image")))
        rows[item["key"]] = info
    return commands


def restore_layout(backup):
    """Вернуть прежнюю таблицу разделов диска после сбоя разметки (disk_layout); ответ - заметка."""
    disk = backup["disk"]
    with DiskLock(disk):
        if backup.get("dump"):
            result = run(["sfdisk", "--quiet", "--no-reread", disk], stdin=backup["dump"], timeout=120, check=False)
        else:
            result = run(["wipefs", "-a", disk], timeout=120, check=False)
        run(["partx", "-u", disk], timeout=60, check=False)
    settle()
    if result.returncode != 0:
        return "Прежняя таблица разделов %s не возвращена: %s" % (disk, (result.stderr or "").strip())
    return "Возвращена прежняя таблица разделов %s" % disk


def size_small(device, dry):
    """Раздел получит резервную копию перед очисткой (не больше BACKUP_MAX)."""
    size = device_size(device) if os.path.exists(device) else 0
    return 0 < size <= BACKUP_MAX


def make_partition(step, no_tell, dry, created, wiped, ctx=None):
    """Создать раздел в свободном месте или очистить заменяемый; путь устройства и команды."""
    commands = []
    if step["do"] == "replace":
        device = step["device"]
        live = step.get("unmount") or []
        if live and not step.get("released"):
            commands += unmount_live(device, live, dry, ctx)
        if size_small(device, dry):
            commands.append("резервная копия %s -> %s" % (device, backup_dir(ctx["op"]) if ctx else BACKUP_DIR))
        commands.append("wipefs -a %s" % device)
        # При проверке без изменений раздел ещё смонтирован: отключится на лету или после перезагрузки.
        if not ((live or is_true(step.get("after_reboot"))) and dry):
            reason = device_busy(device)
            if reason:
                raise OpError(reason)
        if dry:
            if ctx is not None and boot_critical(device, live) and device_size(device) > BACKUP_MAX:
                raise OpError("Раздел загрузки %s больше %d МиБ: без резервной копии он не заменяется"
                              % (device, BACKUP_MAX // MIB))
            return device, commands
        backup_partition(ctx["op"], device, live)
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
        line = partition_line(label, sector, start, size, kind, step.get("name"), step.get("partuuid") or "")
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


def backup_dir(op):
    return posixpath.join(BACKUP_DIR, check_op(op))


def backup_index(op):
    return read_json(posixpath.join(backup_dir(op), "index.json")) or {}


def boot_critical(device, points):
    """Раздел загрузки: EFI (тип или vfat) или точка /boot... - без его копии очистка запрещена."""
    info = blkid(device)
    kind = (run(["blkid", "-p", "-s", "PART_ENTRY_TYPE", "-o", "value", device], timeout=30, check=False).stdout or "")
    if kind.strip().lower() == ESP_GUID or info.get("fstype") == "vfat":
        return True
    return any(p == "/boot" or p.startswith("/boot/") or p == "/efi" for p in points)


def backup_partition(op, device, points):
    """Образ раздела device в BACKUP_DIR до очистки; ответ - путь файла или пустая строка (копия не нужна)."""
    size = device_size(device)
    critical = boot_critical(device, points)
    if size > BACKUP_MAX:
        if critical:
            raise OpError("Раздел загрузки %s больше %d МиБ: резервная копия перед заменой не делается, "
                          "замена отменена" % (device, BACKUP_MAX // MIB))
        return ""
    directory = backup_dir(op)
    os.makedirs(directory, 0o700, exist_ok=True)
    stat = os.statvfs(directory)
    if stat.f_bavail * stat.f_frsize < size + BACKUP_RESERVE:
        if critical:
            raise OpError("На корневой ФС нет %d МиБ для резервной копии раздела загрузки %s: замена отменена"
                          % ((size + BACKUP_RESERVE) // MIB, device))
        return ""
    phase("Резервная копия %s" % device)
    path = posixpath.join(directory, re.sub(r"[^0-9A-Za-z]", "_", device) + ".img")
    with open(device, "rb") as src, open(path, "wb") as dst:
        while True:
            data = src.read(CHUNK)
            if not data:
                break
            dst.write(data)
        dst.flush()
        os.fsync(dst.fileno())
    if os.path.getsize(path) != size:
        raise OpError("Резервная копия %s неполная: замена отменена" % device)
    index = backup_index(op)
    index[device] = {"file": path, "size": size, "points": list(points)}
    write_json(posixpath.join(directory, "index.json"), index)
    return path


def restore_partition(op, device):
    """Вернуть раздел из резервной копии операции; True - вернули (точки подключены обратно)."""
    item = backup_index(op).get(device)
    if not isinstance(item, dict) or not os.path.isfile(str(item.get("file"))):
        return False
    if device_busy(device):
        return False
    phase("Возврат %s из резервной копии" % device)
    with open(item["file"], "rb") as src:
        fd = os.open(device, os.O_WRONLY)
        try:
            while True:
                data = src.read(CHUNK)
                if not data:
                    break
                view = memoryview(data)
                while view:
                    view = view[os.write(fd, view):]
            os.fsync(fd)
        finally:
            os.close(fd)
    settle()
    points = [p for p in item.get("points") or [] if isinstance(p, str)]
    remount_points(sorted(points, key=lambda t: (t.count("/"), t)), device)
    return True


def drop_backups(op):
    shutil.rmtree(backup_dir(op), ignore_errors=True)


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
    screen_write("Удаление разделов неудавшегося переноса")
    no_tell = sfdisk_no_tell()
    done = []
    created = []
    restored = []
    for item in params.get("items") or []:
        device = item.get("device") or ""
        # Раздел, куда дописывались файлы, не очищается никогда: его данные остаются.
        if not device or is_true(item.get("merge")) or device_busy(device):
            continue
        if not item.get("created") and restore_partition(params["op"], device):
            restored.append(device)
            continue
        run(["wipefs", "-a", device], timeout=120, check=False)
        if item.get("created") and item.get("disk") and as_int(item.get("number")):
            created.append((item["disk"], as_int(item["number"])))
        done.append(device)
    rollback(created, no_tell)
    return {"done": done, "restored": restored}


def resize_partition(disk, number, device, new_size, no_tell):
    """Новый конец раздела (начало то же) и проверка, что ядро его увидело."""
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


def shrink_btrfs(step, no_tell, dry, ctx=None):
    """Уменьшить btrfs и его раздел до step["size"] байт; несмонтированный монтируется на время."""
    device, disk, number = step["device"], step["disk"], as_int(step.get("number"))
    new_size = as_int(step.get("size"))
    fs_size = new_size - 16 * MIB
    commands = ["btrfs filesystem resize <devid>:%d <точка монтирования>" % fs_size,
                "sfdisk -N %d %s <<< ', %dMiB'" % (number, disk, new_size // MIB),
                "partx -u --nr %d %s" % (number, disk),
                "btrfs filesystem resize <devid>:max <точка монтирования>"]
    mount = mount_of_device(device)
    any_mount = mounts_of(parse_mountinfo(read_text("/proc/self/mountinfo")), device, node_majmin(device))
    if not mount and any_mount:
        raise OpError("%s смонтирован только для чтения: сжатие невозможно" % device)
    if not mount:
        commands.insert(0, "mount -o subvolid=5 %s <временная точка>" % device)
    if dry:
        return commands
    temp = None
    try:
        if not mount:
            op = check_op((ctx or {}).get("op") or "")
            temp = TempMount(device, posixpath.join(op_dir(op), "shrink-" + re.sub(r"[^0-9A-Za-z]", "_", device)),
                             "rw,subvolid=5", "btrfs")
            mount = temp.__enter__()
        show = run(["btrfs", "filesystem", "show", mount], timeout=60).stdout
        devids = re.findall(r"^\s*devid\s+(\d+)", show, re.M)
        if len(devids) != 1:
            raise OpError("btrfs на нескольких устройствах")
        devid = devids[0]
        phase("Сжатие %s" % device)
        run(["btrfs", "filesystem", "resize", "%s:%d" % (devid, fs_size), mount], timeout=7200)
        resize_partition(disk, number, device, new_size, no_tell)
        run(["btrfs", "filesystem", "resize", "%s:max" % devid, mount], timeout=600)
    finally:
        if temp is not None:
            temp.close()
    return commands


def shrink_ext(step, no_tell, dry, ctx):
    """Уменьшить ext2/3/4 и его раздел до step["size"] байт без перезагрузки.

    Смонтированный раздел (точки step["unmount"]) отключается на время сжатия: всё, что в нём
    работает, завершается; после сжатия точки подключаются обратно.
    """
    device, disk, number = step["device"], step["disk"], as_int(step.get("number"))
    new_size = as_int(step.get("size"))
    fs_k = (new_size - 16 * MIB) // 1024
    planned = [m for m in step.get("unmount") or [] if isinstance(m, str)]
    local = {"notes": ctx["notes"], "remount": [], "op": ctx.get("op")}
    commands = []
    if planned:
        commands += unmount_live(device, planned, dry, local)
    commands += ["e2fsck -f -y %s" % device, "resize2fs %s %dK" % (device, fs_k),
                 "sfdisk -N %d %s <<< ', %dMiB'" % (number, disk, new_size // MIB),
                 "partx -u --nr %d %s" % (number, disk), "resize2fs %s" % device]
    commands += ["mount %s" % point for point in planned]
    if dry:
        if not planned:
            reason = device_busy(device)
            if reason:
                raise OpError(reason)
        return commands
    try:
        reason = device_busy(device)
        if reason:
            raise OpError(reason)
        if blkid(device).get("fstype") not in EXT:
            raise OpError("%s - не ext2/3/4: сжатие невозможно" % device)
        current = as_int(read_text("/sys/class/block/%s/size" % posixpath.basename(device)).strip()) * 512
        if current and new_size >= current:
            raise OpError("%s уже не больше %d МиБ: план устарел, повторите анализ" % (device, new_size // MIB))
        phase("Проверка ФС %s" % device)
        result = run(["e2fsck", "-f", "-y", device], timeout=7200, check=False)
        if result.returncode >= 4:
            tail = (result.stdout or result.stderr or "").strip().splitlines()
            raise OpError("e2fsck %s: код %d %s" % (device, result.returncode, tail[-1] if tail else ""))
        phase("Сжатие %s" % device)
        run(["resize2fs", device, "%dK" % fs_k], timeout=7200)
        resize_partition(disk, number, device, new_size, no_tell)
        run(["resize2fs", device], timeout=3600)
    finally:
        if planned:
            ctx["notes"].extend(remount_points(planned, device) + remount_points(local["remount"]))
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
            # Поток btrfs send идёт только из снимков только для чтения: несмонтированный раздел
            # для их создания подключается на запись (снимки удаляются в close).
            send = p.get("format") == "send" and method in ("snapshot", "ro-mount")
            readonly = method in ("ro-mount", "mounted-ro") and not send
            options = "subvolid=5" + (",ro" if readonly else "")
            top = TempMount(device, posixpath.join(self.directory, "src-top"), options)
            top.__enter__()
            self.mounts.append(top)
            self._save()
            subvols = safe_subvols(p.get("subvolumes"))
            if method == "snapshot" or send:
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


def safe_subvols(values):
    """Пути подтомов от верхнего тома без выхода за его пределы."""
    return [s for s in values or [] if isinstance(s, str) and s and not s.startswith("/")
            and ".." not in s.split("/")]


class FrameWriter:
    """Кадры потока btrfs: описание элемента, его данные кусками, конец элемента, конец потока."""

    def __init__(self, write):
        self.write = write

    def record(self, kind, payload=b""):
        self.write(FRAME_HEAD.pack(kind, len(payload)) + payload)

    def header(self, item):
        self.record(b"H", json.dumps(item, ensure_ascii=False).encode("utf-8"))

    def data(self, chunk):
        for offset in range(0, len(chunk), FRAME_MAX):
            self.record(b"D", chunk[offset:offset + FRAME_MAX])

    def end(self):
        self.record(b"E")

    def finish(self):
        self.record(b"Z")


def read_exact(read, size, start=False):
    """Ровно size байт; конец потока посреди кадра - ошибка (в начале потока - «поток пуст»)."""
    parts = []
    left = size
    while left:
        data = read(left)
        if not data:
            if start and left == size:
                raise OpError("Поток данных пуст: источник ничего не передал")
            raise OpError("Поток данных оборвался")
        parts.append(data)
        left -= len(data)
    return b"".join(parts)


def read_frames(read):
    """Кадры потока: (тип, данные) до кадра Z включительно."""
    first = True
    while True:
        kind, size = FRAME_HEAD.unpack(read_exact(read, FRAME_HEAD.size, start=first))
        first = False
        if kind not in (b"H", b"D", b"E", b"Z") or size > FRAME_MAX:
            raise OpError("Неверный поток данных")
        yield kind, read_exact(read, size) if size else b""
        if kind == b"Z":
            return


def pump_process(proc, frames, done, total, last):
    """Вывод процесса кадрами данных; ответ - (передано, время последнего хода)."""
    try:
        while True:
            data = read_chunk(proc.stdout)
            if not data:
                break
            frames.data(data)
            done += len(data)
            if time.time() - last > 0.5:
                emit_progress(done, max(total, done))
                last = time.time()
    except BaseException:
        proc.kill()
        raise
    return done, last


def log_tail(log):
    log.seek(0)
    tail = [line.strip() for line in log.read().splitlines() if line.strip()][-3:]
    log.close()
    return " ".join(tail)


def produce_send(params, source, packer, directory, pids, total, xattrs, acls):
    """Поток btrfs: подтома командой "btrfs send" (родители раньше вложенных), затем tar верхнего тома
    (без подтомов: у них свои номера устройств). Каждый подтом отправляется целиком: "-c" без "-p"
    требует найти родителя среди источников общих данных и для несвязанных подтомов отказывает."""
    frames = FrameWriter(packer.write)
    done = 0
    last = 0.0
    for prefix, path in source.items:
        if not prefix:
            continue
        frames.header({"kind": "send", "path": prefix, "name": posixpath.basename(path)})
        log = open(posixpath.join(directory, "send.err"), "w+")
        proc = subprocess.Popen(["btrfs", "send", path], stdout=subprocess.PIPE, stderr=log)
        pids.add(proc)
        done, last = pump_process(proc, frames, done, total, last)
        code = proc.wait()
        tail = log_tail(log)
        if code != 0:
            raise OpError("btrfs send %s: %s" % (prefix, tail or "код %d" % code))
        frames.end()
    top = next((path for prefix, path in source.items if not prefix), None)
    if top:
        frames.header({"kind": "tar", "path": ""})
        log = open(posixpath.join(directory, "tar.err"), "w+")
        tar = subprocess.Popen(tar_create_command(top, "", "btrfs", False, xattrs, acls), stdout=subprocess.PIPE,
                               stderr=log)
        pids.add(tar)
        done, last = pump_process(tar, frames, done, total, last)
        code = tar.wait()
        tail = log_tail(log)
        if code != 0:
            raise OpError("tar: %s" % (tail or "код %d" % code))
        frames.end()
    frames.finish()
    return done


class Packer:
    """Сжатие потока для sink: write(кусок), close(); без сжатия куски идут прямо в sink."""

    def __init__(self, kind, sink, pids):
        self.sink = sink
        self.errors = []
        self.comp = None
        self.reader = None
        command = compressor(kind)
        if command:
            self.comp = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            pids.add(self.comp)
            self.reader = threading.Thread(target=self._pump, daemon=True)
            self.reader.start()

    def _pump(self):
        try:
            while True:
                data = read_chunk(self.comp.stdout)
                if not data:
                    break
                self.sink(data)
        except Exception as error:  # noqa: BLE001 - ошибка приёмника завершает передачу
            self.errors.append(error)
            self.comp.kill()

    def write(self, data):
        if self.errors:
            raise self.errors[0]
        if self.comp is not None:
            self.comp.stdin.write(data)
        else:
            self.sink(data)

    def close(self):
        if self.comp is None:
            return
        self.comp.stdin.close()
        self.comp.wait()
        self.reader.join()
        if self.errors:
            raise self.errors[0]
        if self.comp.returncode != 0:
            raise OpError("Сжатие завершилось с кодом %d" % self.comp.returncode)

    def kill(self):
        if self.comp is not None and self.comp.poll() is None:
            self.comp.kill()


def device_size(device):
    return as_int(read_text("/sys/class/block/%s/size" % posixpath.basename(os.path.realpath(device))).strip()) * 512


def produce_image(params, sink, pids):
    """Раздел источника образом целиком -> (сжатие) -> sink; для ФС, которую скрипт не разбирает."""
    device = params["device"]
    if majmin_changed(device, params.get("majmin")):
        raise OpError("Устройство %s изменилось после анализа" % device)
    if mount_of_device(device):
        raise OpError("%s смонтирован на запись: копия образом невозможна" % device)
    total = device_size(device) or as_int(params.get("used"))
    packer = Packer(params.get("compression") or "none", sink, pids)
    done = 0
    last = 0.0
    phase("Передача образа")
    emit_progress(0, total)
    fd = os.open(device, os.O_RDONLY)
    try:
        while True:
            data = os.read(fd, CHUNK)
            if not data:
                break
            packer.write(data)
            done += len(data)
            if time.time() - last > 0.5:
                emit_progress(done, max(total, done))
                last = time.time()
        packer.close()
    except BaseException:
        packer.kill()
        raise
    finally:
        os.close(fd)
    emit_progress(done, max(total, done))
    return {"bytes": done, "warnings": []}


def produce(params, sink, pids):
    """tar каталогов источника -> (сжатие) -> sink(кусок); ход по байтам tar от занятого."""
    if params.get("method") == "image":
        return produce_image(params, sink, pids)
    directory = op_dir(params["op"])
    total = as_int(params.get("used"))
    help_text = run(["tar", "--help"], timeout=30, check=False).stdout
    xattrs = "--xattrs" in help_text
    acls = "--acls" in help_text
    source = Source(params, directory)
    warnings = []
    packer = None
    try:
        phase("Подготовка источника")
        source.open()
        packer = Packer(params.get("compression") or "none", sink, pids)
        done = 0
        last = 0.0
        phase("Передача")
        emit_progress(0, total)
        if params.get("format") == "send":
            # Приёмник ждёт кадры: без снимков (смонтирован только для чтения) поток не подменяется tar.
            if params["fstype"] != "btrfs" or not source.snapshots:
                raise OpError("Поток btrfs send невозможен: нет снимков подтомов")
            done = produce_send(params, source, packer, directory, pids, total, xattrs, acls)
            packer.close()
            emit_progress(done, max(total, done))
            return {"bytes": done, "warnings": warnings}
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
                    packer.write(data)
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
        packer.close()
        emit_progress(done, max(total, done))
        return {"bytes": done, "warnings": warnings}
    except BaseException:
        if packer is not None:
            packer.kill()
        raise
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

    mapping: {"uuid": {старый: новый}, "partuuid": {старый: новый}, "device": {путь: "UUID=новый"},
    "subvols": {ключ раздела источника: {номер подтома: путь}}} (ключ - UUID в нижнем регистре,
    "PARTUUID=" + PARTUUID или путь устройства): subvolid=N у строк btrfs становится subvol=/путь,
    номера подтомов у копии другие.
    Ответ: (текст, предупреждения о строках, которые ведут на разделы, которых нет на цели)."""
    uuids = {k.lower(): v for k, v in (mapping.get("uuid") or {}).items()}
    partuuids = {k.lower(): v for k, v in (mapping.get("partuuid") or {}).items()}
    devices = dict(mapping.get("device") or {})
    subvols = mapping.get("subvols") or {}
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
        if key == "UUID":
            old_key = value.lower()
        elif key == "PARTUUID":
            old_key = "PARTUUID=" + value.lower()
        elif spec.startswith("/dev/disk/by-uuid/"):
            old_key = spec.rsplit("/", 1)[1].lower()
        elif spec.startswith("/dev/disk/by-partuuid/"):
            old_key = "PARTUUID=" + spec.rsplit("/", 1)[1].lower()
        else:
            old_key = spec
        rest = match.group(5)
        ids = subvols.get(old_key)
        columns = re.match(r"^(\s+)(\S+)(\s+)(\S+)(.*)$", rest, re.S)
        if isinstance(ids, dict) and columns and columns.group(2) == "btrfs":
            options, unknown = subvolid_to_path(columns.group(4), ids)
            if unknown:
                warnings.append("fstab копии: subvolid=%s (%s) - такого подтома у источника нет"
                                % (unknown, _unescape(match.group(4))))
            rest = columns.group(1) + columns.group(2) + columns.group(3) + options + columns.group(5)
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
            out.append(match.group(1) + new + match.group(3) + match.group(4) + rest)
            continue
        if not known:
            warnings.append("fstab копии: %s (%s) - раздела нет на цели" % (spec, _unescape(match.group(4))))
        out.append(match.group(1) + spec + match.group(3) + match.group(4) + rest)
    return "".join(out), warnings


def subvolid_to_path(options, ids):
    """subvolid=N в параметрах монтирования btrfs -> subvol=/путь по номерам подтомов ids.

    Если путь уже указан (subvol=), номер просто убирается: у копии номера другие. Верхний том
    (5) одинаков у всех. Ответ: (параметры, номер, которого нет в ids, или пустая строка)."""
    items = options.split(",")
    if not any(item.startswith("subvolid=") for item in items):
        return options, ""
    has_path = any(item.startswith("subvol=") for item in items)
    out = []
    unknown = ""
    for item in items:
        if item.startswith("subvolid="):
            number = item[len("subvolid="):]
            if number == "5":
                out.append(item)
            elif has_path:
                continue
            elif number in ids:
                out.append("subvol=/" + str(ids[number]).lstrip("/"))
            else:
                unknown = number
                out.append(item)
            continue
        out.append(item)
    return ",".join(out), unknown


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


def fix_boot_configs(root, mapping):
    """UUID разделов источника в настройках загрузчика копии раздела EFI -> разделы цели.

    Ответ - заметки (какие файлы изменены)."""
    uuids = dict((k.lower(), v) for k, v in (mapping.get("uuid") or {}).items() if k and v and k.lower() != v.lower())
    if not uuids:
        return []
    pattern = re.compile("|".join(re.escape(k) for k in sorted(uuids, key=len, reverse=True)), re.I)
    changed = []
    for folder, _dirs, files in os.walk(root):
        for name in files:
            if not name.lower().endswith(BOOT_CONFIGS):
                continue
            path = posixpath.join(folder, name)
            try:
                if os.path.islink(path) or os.path.getsize(path) > MIB:
                    continue
                with open(path, "rb") as handle:
                    text = handle.read().decode("utf-8", "surrogateescape")
            except OSError:
                continue
            new = pattern.sub(lambda match: uuids[match.group(0).lower()], text)
            if new != text:
                with open(path, "wb") as handle:
                    handle.write(new.encode("utf-8", "surrogateescape"))
                changed.append(posixpath.relpath(path, root))
    if not changed:
        return []
    return ["Загрузчик: ссылки на разделы источника заменены разделами цели в %s" % ", ".join(sorted(changed)[:6])]


# Настройки загрузки внутри корня системы или раздела /boot, где разделы названы UUID (root=UUID=...,
# search --fs-uuid): пути от корня ФС.
SYSTEM_BOOT_FILES = ("etc/default/grub", "etc/kernel/cmdline", "boot/grub2/grub.cfg", "boot/grub/grub.cfg",
                     "boot/grub2/grubenv", "grub2/grub.cfg", "grub/grub.cfg", "grub2/grubenv")
SYSTEM_BOOT_DIRS = ("boot/loader/entries", "loader/entries")


def grubenv_fit(text, size):
    """Блок окружения GRUB - ровно size байт: разница длины снимается с заполнителя «#» в конце или
    добавляется к нему. None - заполнителя не хватает."""
    diff = len(text) - size
    if diff <= 0:
        return text + "#" * -diff
    if len(text) - len(text.rstrip("#")) < diff:
        return None
    return text[:size]


def fix_system_boot(root, subvols, mapping):
    """UUID разделов источника в настройках загрузки копии корня или /boot -> разделы цели.

    Корень с новым UUID (раздел цели сохранил свой) иначе не находился при загрузке: записи BLS и grub.cfg
    копии вели на корень источника. Ответ - заметки (какие файлы изменены)."""
    uuids = dict((k.lower(), v) for k, v in (mapping.get("uuid") or {}).items() if k and v and k.lower() != v.lower())
    if not uuids:
        return []
    pattern = re.compile("|".join(re.escape(k) for k in sorted(uuids, key=len, reverse=True)), re.I)
    changed, skipped = [], []
    for base in [root] + [posixpath.join(root, s) for s in subvols or []]:
        paths = [posixpath.join(base, rel) for rel in SYSTEM_BOOT_FILES]
        for rel in SYSTEM_BOOT_DIRS:
            folder = posixpath.join(base, rel)
            try:
                paths += [posixpath.join(folder, n) for n in sorted(os.listdir(folder)) if n.endswith(".conf")]
            except OSError:
                continue
        for path in paths:
            try:
                if os.path.islink(path) or not os.path.isfile(path) or os.path.getsize(path) > MIB:
                    continue
                with open(path, "rb") as handle:
                    text = handle.read().decode("utf-8", "surrogateescape")
            except OSError:
                continue
            new = pattern.sub(lambda match: uuids[match.group(0).lower()], text)
            if new == text:
                continue
            if path.endswith("grubenv"):
                new = grubenv_fit(new, len(text))
                if new is None:
                    skipped.append(posixpath.relpath(path, root))
                    continue
            with open(path, "wb") as handle:
                handle.write(new.encode("utf-8", "surrogateescape"))
            changed.append(posixpath.relpath(path, root))
    notes = []
    if changed:
        notes.append("Загрузка: ссылки на разделы источника заменены разделами цели в %s" % ", ".join(changed[:6]))
    if skipped:
        notes.append("Загрузка: %s не изменён (нет места в блоке окружения GRUB), проверьте параметры ядра"
                     % ", ".join(skipped))
    return notes


def receive_image(params, stdin_fd=0, progress=None):
    """Принять образ раздела источника прямо в раздел params["device"]."""
    op = check_op(params.get("op"))
    directory = op_dir(op)
    device = params["device"]
    reason = device_busy(device)
    if reason:
        raise OpError(reason)
    size = as_int(params.get("size"))
    capacity = device_size(device)
    if size and capacity and capacity < size:
        raise OpError("Раздел %s меньше образа (%d МиБ из %d МиБ)" % (device, capacity // MIB, size // MIB))
    safe = re.sub(r"[^0-9A-Za-z]", "_", device)
    pids = Pids(directory, "receive-" + safe)
    ok = False
    total = 0
    written = [0]
    errors = []
    dec = None
    fd = os.open(device, os.O_WRONLY | getattr(os, "O_EXCL", 0))
    screen_write("Приём образа %s в %s" % (params.get("key") or "", device))
    meter = ScreenMeter("Записано " + device, size)

    def put(data):
        nonlocal progress
        if capacity and written[0] + len(data) > capacity:
            raise OpError("Образ больше раздела %s" % device)
        view = memoryview(data)
        while view:
            count = os.write(fd, view)
            view = view[count:]
        written[0] += len(data)
        meter.tick(written[0])
        if progress is not None:
            try:
                progress(written[0], size)
            except Exception:
                # Отказ вывода на консоль не должен сорвать начатую запись раздела.
                progress = None

    try:
        command = decompressor(params.get("compression") or "none")
        if command:
            dec = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            pids.add(dec)

            def feed():
                count = 0
                try:
                    while True:
                        data = os.read(stdin_fd, CHUNK)
                        if not data:
                            break
                        count += len(data)
                        dec.stdin.write(data)
                except Exception as error:  # noqa: BLE001 - причина уходит итогом приёма
                    errors.append(error)
                finally:
                    errors.append(count)
                    try:
                        dec.stdin.close()
                    except OSError:
                        pass

            feeder = threading.Thread(target=feed, daemon=True)
            feeder.start()
            while True:
                data = read_chunk(dec.stdout)
                if not data:
                    break
                put(data)
            feeder.join()
            if dec.wait() != 0:
                raise OpError("Распаковка сжатого потока завершилась с кодом %d" % dec.returncode)
            failures = [e for e in errors if isinstance(e, Exception)]
            if failures:
                raise OpError("Приём образа: %s" % failures[0])
            total = sum(e for e in errors if isinstance(e, int))
        else:
            while True:
                data = os.read(stdin_fd, CHUNK)
                if not data:
                    break
                total += len(data)
                put(data)
        os.fsync(fd)
        meter.tick(written[0], final=True)
        if written[0] == 0:
            raise OpError("Поток данных пуст: источник ничего не передал")
        if size and written[0] != size:
            raise OpError("Образ передан не полностью (%d МиБ из %d МиБ)" % (written[0] // MIB, size // MIB))
        ok = True
    finally:
        if dec is not None and dec.poll() is None:
            dec.kill()
        os.close(fd)
        pids.close()
        if not ok:
            run(["wipefs", "-a", device], timeout=120, check=False)
    settle()
    warnings = []
    note = set_fs_uuid(device, params.get("keep_uuid") or "")
    if note:
        warnings.append(note)
    info = blkid(device)
    return {"key": params.get("key"), "device": device, "bytes": total, "warnings": warnings, "uuid": info["uuid"],
            "partuuid": info["partuuid"]}


class StreamInput:
    """Принимаемый поток: распаковка (если есть) и чтение кусками; total - принято байтов из stdin."""

    def __init__(self, compression, stdin_fd, pids, meter):
        self.fd = stdin_fd
        self.meter = meter
        self.total = 0
        self.errors = []
        self.dec = None
        self.thread = None
        command = decompressor(compression or "none")
        if command:
            self.dec = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            pids.add(self.dec)
            self.thread = threading.Thread(target=self._feed, daemon=True)
            self.thread.start()

    def _take(self, size):
        data = os.read(self.fd, size)
        self.total += len(data)
        self.meter.tick(self.total)
        return data

    def _feed(self):
        try:
            while True:
                data = self._take(CHUNK)
                if not data:
                    break
                self.dec.stdin.write(data)
        except Exception as error:  # noqa: BLE001 - причина уходит итогом приёма
            self.errors.append(error)
        finally:
            try:
                self.dec.stdin.close()
            except OSError:
                pass

    def read(self, size):
        if self.dec is not None:
            return self.dec.stdout.read(size)
        return self._take(size)

    def finish(self):
        """Дочитать хвост и проверить распаковку."""
        while self.read(CHUNK):
            pass
        if self.dec is not None:
            self.thread.join()
            if self.dec.wait() != 0:
                raise OpError("Распаковка сжатого потока завершилась с кодом %d" % self.dec.returncode)
            if self.errors:
                raise OpError("Приём потока: %s" % self.errors[0])
        self.meter.tick(self.total, final=True)

    def kill(self):
        if self.dec is not None and self.dec.poll() is None:
            self.dec.kill()


def place_subvolume(src, final, merge):
    """Принятый подтом (только для чтения) -> снимок на запись на его месте; при дописывании в
    существующий каталог - копия файлов (общие данные через reflink)."""
    parent = posixpath.dirname(final)
    if not os.path.isdir(parent):
        os.makedirs(parent, 0o755)
    if os.path.lexists(final):
        if os.path.islink(final) or not os.path.isdir(final):
            raise OpError("%s: на цели это не каталог" % final)
        if not merge and not os.listdir(final):
            # Пустой каталог на месте вложенного подтома в копии родителя.
            os.rmdir(final)
        else:
            run(["cp", "-a", "--reflink=auto", src + "/.", final + "/"], timeout=86400)
            return
    run(["btrfs", "subvolume", "snapshot", src, final], timeout=600)


def drop_staging(staging):
    """Удалить принятые подтома и каталог приёма."""
    if not os.path.isdir(staging):
        return
    for name in sorted(os.listdir(staging)):
        path = posixpath.join(staging, name)
        if run(["btrfs", "subvolume", "delete", path], timeout=600, check=False).returncode != 0 and os.path.isdir(path):
            shutil.rmtree(path, ignore_errors=True)
    try:
        os.rmdir(staging)
    except OSError:
        pass


def receive_frames(params, root, stream, directory, pids, merge, xattrs, acls):
    """Кадры потока btrfs в смонтированный верхний том root: подтома через "btrfs receive" во временный
    каталог и снимком на место, верхний том - tar. Принятые подтома удаляются в конце (снимки на
    местах делят с ними данные)."""
    staging = posixpath.join(root, ".dno-clone-recv-" + check_op(params.get("op")))
    proc = log = item = None
    try:
        for kind, payload in read_frames(stream.read):
            if kind == b"H":
                if proc is not None:
                    raise OpError("Неверный поток данных: элемент не закончен")
                try:
                    item = json.loads(payload.decode("utf-8"))
                except ValueError:
                    raise OpError("Неверный поток данных")
                if not isinstance(item, dict):
                    raise OpError("Неверный поток данных")
                if item.get("kind") == "send":
                    if not safe_subvols([item.get("path")]) or not NAME_RE.match(str(item.get("name") or "")):
                        raise OpError("Неверный поток данных: путь подтома")
                    os.makedirs(staging, 0o700, exist_ok=True)
                    command = ["btrfs", "receive", staging]
                elif item.get("kind") == "tar":
                    command = tar_extract_command(root, "btrfs", xattrs, acls)
                else:
                    raise OpError("Неверный поток данных: элемент %s" % item.get("kind"))
                log = open(posixpath.join(directory, "receive-item.err"), "w+")
                proc = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=log, stderr=log)
                pids.add(proc)
            elif kind == b"D":
                if proc is None:
                    raise OpError("Неверный поток данных: данные без элемента")
                try:
                    proc.stdin.write(payload)
                except OSError:
                    proc.wait()
                    name = "btrfs receive %s" % item.get("path") if item.get("kind") == "send" else "tar"
                    raise OpError("%s: %s" % (name, log_tail(log) or "приём прерван"))
            elif kind == b"E":
                if proc is None:
                    raise OpError("Неверный поток данных: конец без элемента")
                proc.stdin.close()
                code = proc.wait()
                tail = log_tail(log)
                proc = None
                if code != 0:
                    name = "btrfs receive %s" % item.get("path") if item.get("kind") == "send" else "tar"
                    raise OpError("%s: %s" % (name, tail or "код %d" % code))
                if item.get("kind") == "send":
                    place_subvolume(posixpath.join(staging, item["name"]), posixpath.join(root, item["path"]), merge)
            elif kind == b"Z" and proc is not None:
                raise OpError("Неверный поток данных: элемент не закончен")
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
        drop_staging(staging)


def mark_readonly(root, paths):
    """Подтома, которые у источника только для чтения, становятся такими и на цели."""
    warnings = []
    for path in safe_subvols(paths):
        target = posixpath.join(root, path)
        if os.path.isdir(target) and run(["btrfs", "property", "set", "-ts", target, "ro", "true"], timeout=60,
                                         check=False).returncode != 0:
            warnings.append("Подтом %s не удалось сделать только для чтения" % path)
    return warnings


def receive_into(params, stdin_fd=0):
    """Принять поток в раздел params["device"]: в новую ФС (создана разметкой) или с merge - дописать
    файлы в существующую ФС (раздел может быть смонтирован; он не очищается и при ошибке). Образ -
    прямо в раздел."""
    if is_true(params.get("image")):
        return receive_image(params, stdin_fd)
    op = check_op(params.get("op"))
    directory = op_dir(op)
    device, fstype = params["device"], params["fstype"]
    merge = is_true(params.get("merge"))
    fmt = params.get("format") or "tar"
    if merge:
        if not node_majmin(device):
            raise OpError("Нет устройства %s" % device)
        mounts = mounts_of(parse_mountinfo(read_text("/proc/self/mountinfo")), device, node_majmin(device))
        if mounts and all(m["ro"] for m in mounts):
            raise OpError("Раздел %s смонтирован только для чтения" % device)
    else:
        reason = device_busy(device)
        if reason:
            raise OpError(reason)
    if fmt == "send" and fstype != "btrfs":
        raise OpError("Поток btrfs можно принять только в btrfs")
    options = "rw"
    if fstype == "btrfs":
        options += ",subvolid=5"
        compress = params.get("compress") or ""
        if not merge and COMPRESS_RE.match(compress) and compress:
            # Данные источника были сжаты: копия пишется с тем же сжатием, иначе занимала бы больше.
            options += "," + compress
    safe = re.sub(r"[^0-9A-Za-z]", "_", device)
    pids = Pids(directory, "receive-" + safe)
    dst = TempMount(device, posixpath.join(directory, "dst-" + safe), options, fstype)
    ok = False
    screen_write("%s раздела %s в %s" % ("Копирование файлов" if merge else "Приём", params.get("key") or "", device))
    meter = ScreenMeter("Принято " + device)
    stream = None
    try:
        dst.__enter__()
        subvols = safe_subvols(params.get("subvolumes"))
        help_text = run(["tar", "--help"], timeout=30, check=False).stdout
        xattrs, acls = "--xattrs" in help_text, "--acls" in help_text
        if fstype == "btrfs" and fmt != "send":
            for path in sorted(subvols, key=lambda s: (s.count("/"), s)):
                target = posixpath.join(dst.path, path)
                if merge and os.path.lexists(target):
                    continue
                os.makedirs(posixpath.dirname(target), exist_ok=True)
                run(["btrfs", "subvolume", "create", target], timeout=120)
        stream = StreamInput(params.get("compression"), stdin_fd, pids, meter)
        if fmt == "send":
            receive_frames(params, dst.path, stream, directory, pids, merge, xattrs, acls)
            stream.finish()
        else:
            log = open(posixpath.join(directory, "untar-%s.err" % safe), "w+")
            tar = subprocess.Popen(tar_extract_command(dst.path, fstype, xattrs, acls), stdin=subprocess.PIPE,
                                   stderr=log)
            pids.add(tar)
            broken = False
            try:
                while True:
                    data = stream.read(CHUNK)
                    if not data:
                        break
                    tar.stdin.write(data)
                tar.stdin.close()
            except BrokenPipeError:
                # tar завершился сам (ошибка записи, нет места): причина - в его выводе.
                broken = True
            except BaseException:
                tar.kill()
                raise
            code = tar.wait()
            tail = log_tail(log)
            if code != 0 or broken:
                raise OpError("tar: %s" % (tail or "код %d" % code))
            stream.finish()
            if stream.total == 0:
                raise OpError("Поток данных пуст: источник ничего не передал")
        warnings = []
        notes = []
        if not merge:
            default = params.get("default_subvol") or ""
            if fstype == "btrfs" and default and default in subvols:
                run(["btrfs", "subvolume", "set-default", posixpath.join(dst.path, default)], timeout=60)
            if fstype == "btrfs":
                warnings += mark_readonly(dst.path, params.get("readonly"))
            warnings += fix_copied_fstab(dst.path, subvols if fstype == "btrfs" else [], params.get("fstab_map") or {})
            if fstype == "vfat":
                notes = fix_boot_configs(dst.path, params.get("fstab_map") or {})
            else:
                notes = fix_system_boot(dst.path, subvols if fstype == "btrfs" else [], params.get("fstab_map") or {})
        run(["sync"], timeout=600, check=False)
        ok = True
        screen_write("Раздел %s готов" % device)
        return {"key": params.get("key"), "device": device, "bytes": stream.total, "warnings": warnings,
                "notes": notes}
    finally:
        if stream is not None:
            stream.kill()
        dst.close()
        pids.close()
        if not ok and not merge and not device_busy(device):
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


def resolve_spec(spec):
    """Устройство (настоящий путь) источника строки fstab: "" - устройства нет, None - источник не
    устройство (tmpfs, сетевой ресурс, bind)."""
    kinds = (("UUID=", "by-uuid", "-U"), ("PARTUUID=", "by-partuuid", "-t"), ("LABEL=", "by-label", "-L"))
    for prefix, folder, flag in kinds:
        if spec[:len(prefix)].upper() == prefix:
            value = spec[len(prefix):].strip('"')
            if not value:
                return ""
            for name in (value, value.lower(), value.upper()):
                path = "/dev/disk/%s/%s" % (folder, name)
                if os.path.exists(path):
                    return os.path.realpath(path)
            if not which("blkid"):
                return ""
            args = ["blkid", "-c", "/dev/null", flag, "PARTUUID=" + value if flag == "-t" else value]
            if flag == "-t":
                args += ["-o", "device"]
            result = run(args, timeout=30, check=False)
            lines = (result.stdout or "").split()
            return os.path.realpath(lines[0]) if result.returncode == 0 and lines else ""
    if spec.startswith("/dev/"):
        return os.path.realpath(spec) if os.path.exists(spec) else ""
    return None


def fstab_spec_exists(spec):
    """Есть ли на хосте устройство источника строки fstab; источники не устройств (tmpfs, сеть) - есть."""
    return resolve_spec(spec) != ""


def _real(path):
    """Настоящий путь устройства (ссылки /dev/disk/... и /dev/mapper раскрываются)."""
    return os.path.realpath(path) if path and os.path.exists(path) else (path or "")


def update_target_fstab(text, replace, append, swaps, resolve=None):
    """Правка fstab цели: замены разделов, новые точки монтирования, swap. Ответ: (текст, предупреждения).

    Строка заменённого раздела ищется по его прежнему UUID или устройству, затем по источнику, который
    и так ведёт на этот раздел (PARTUUID, метка), а если нет и такой - по точке монтирования item["mount"]
    (точка раздела на цели) или item["source_mount"] (точка у источника), когда источник этой строки на
    хосте не найден: UUID раздела, который прежний неудачный перенос уже пересоздал. Иначе раздел остался
    бы без строки и не подключался. Новая точка (append) занимает строку той же точки, если её устройства
    нет. Точку, к которой привязан раздел, функция пишет в item["bound"] (по ней finalize проверяет
    итог). resolve(spec) - устройство источника строки, как у resolve_spec (для тестов)."""
    resolve = resolve or resolve_spec
    warnings = []
    lines = text.splitlines(True)
    if lines and not lines[-1].endswith("\n"):
        lines[-1] += "\n"
    mounts = set(entry["file"] for entry in parse_fstab(text))

    def stale_lines(mount):
        same = [index for index, line in enumerate(lines) if fstab_line_file(line) == mount]
        return same, [index for index in same if resolve(fstab_line_spec(lines[index])) == ""]

    for item in replace or []:
        item.pop("bound", None)
        olds = set()
        if item.get("old_uuid"):
            olds |= {"UUID=" + item["old_uuid"].lower(), "/dev/disk/by-uuid/" + item["old_uuid"].lower()}
        if item.get("device"):
            olds.add(item["device"])
        found = [index for index, line in enumerate(lines) if fstab_norm_line(line) in olds]
        device = _real(item.get("device"))
        if not found and device:
            # PARTUUID и метка раздела переживают замену ФС: строка верна и без правки.
            same = [index for index, line in enumerate(lines)
                    if fstab_line_spec(line) and resolve(fstab_line_spec(line)) == device]
            if same:
                item["bound"] = fstab_line_file(lines[same[0]])
                continue
        if not found:
            for mount in (item.get("mount") or "", item.get("source_mount") or ""):
                if not mount.startswith("/"):
                    continue
                same, stale = stale_lines(mount)
                if stale:
                    found = stale[:1]
                    warnings.append("fstab цели: строка %s ссылалась на несуществующий %s, теперь - на новый раздел"
                                    % (mount, fstab_line_spec(lines[stale[0]])))
                    break
                if same and mount == item.get("mount"):
                    break
        if found:
            item["bound"] = fstab_line_file(lines[found[0]])
        for index in found:
            match = re.match(r"^(\s*)(\S+)(\s+)(\S+)(\s+)(\S+)(.*)$", lines[index], re.S)
            if match:
                fstype = item.get("fstype") or match.group(6)
                rest = match.group(7)
                columns = re.match(r"^(\s+)(\S+)(.*)$", rest, re.S)
                if columns:
                    options = columns.group(2)
                    if fstype != match.group(6):
                        # Параметры прежней ФС новой не подходят (subvol= у ext4, errors= у btrfs).
                        keep = [o for o in options.split(",") if o in ("nofail", "noauto") or o.startswith(HIDE_TAG)]
                        options = ",".join([fstab_options(fstype)[0].split(",")[0]] + keep)
                    elif fstype == "btrfs" and isinstance(item.get("subvols"), dict):
                        # Номера подтомов прежней ФС цели -> пути: у новой ФС номера другие.
                        options, unknown = subvolid_to_path(options, item["subvols"])
                        if unknown:
                            warnings.append("fstab цели: subvolid=%s (%s) - подтом прежней ФС не найден"
                                            % (unknown, _unescape(match.group(4))))
                    rest = columns.group(1) + options + columns.group(3)
                lines[index] = "%s%s%s%s%s%s%s" % (match.group(1), "UUID=" + item["uuid"], match.group(3),
                                                   match.group(4), match.group(5), fstype, rest)
    for item in append or []:
        mount = item.get("mount") or ""
        if not mount.startswith("/") or re.search(r"\s", mount):
            continue
        item.pop("bound", None)
        options, tail = fstab_options(item.get("fstype"))
        compress = item.get("compress") or ""
        if item.get("fstype") == "btrfs" and compress and COMPRESS_RE.match(compress):
            options += "," + compress
        line = "UUID=%s %s %s %s %s\n" % (item["uuid"], mount, item.get("fstype"), options, tail)
        own = "UUID=" + str(item.get("uuid") or "").lower()
        if any(fstab_line_file(text_line) == mount and fstab_norm_line(text_line) == own for text_line in lines):
            # Строка уже ведёт на этот раздел (раздел из образа получил прежний UUID): править нечего.
            item["bound"] = mount
            mounts.add(mount)
            continue
        if mount in mounts:
            _same, stale = stale_lines(mount)
            if not stale:
                warnings.append("Точка %s уже есть в fstab цели: строка не добавлена" % mount)
                continue
            warnings.append("fstab цели: строка %s ссылалась на несуществующий %s, теперь - на новый раздел"
                            % (mount, fstab_line_spec(lines[stale[0]])))
            lines[stale[0]] = line
        else:
            lines.append(line)
        item["bound"] = mount
        mounts.add(mount)
    for item in swaps or []:
        if any(fstab_norm_line(text_line) == "UUID=" + str(item.get("uuid") or "").lower() for text_line in lines):
            continue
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


def fstab_line_spec(line):
    """Источник строки fstab ("" у комментариев и пустых строк)."""
    bits = line.split()
    return bits[0] if len(bits) >= 2 and not bits[0].startswith("#") else ""


def fstab_line_file(line):
    """Точка монтирования строки fstab ("" у комментариев и пустых строк)."""
    bits = line.split()
    return _unescape(bits[1]) if len(bits) >= 2 and not bits[0].startswith("#") else ""


def fstab_norm_line(line):
    spec = fstab_line_spec(line)
    return fstab_norm(spec) if spec else ""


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


def save_fstab(op, original, text, prefix="dno-clone", path="/etc/fstab"):
    """Записать fstab цели (прежний - копией /etc/fstab.<prefix>-<op>); не прошёл проверку - вернуть прежний."""
    backup = "%s.%s-%s" % (path, prefix, op)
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
    if path == "/etc/fstab":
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


def mount_points(points, warnings, failed=None):
    """Подключить точки fstab, которые ещё не подключены; failed - точки с ошибкой mount (вместо warnings)."""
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
            message = "Не удалось подключить %s: %s" % (point, text[-1] if text else "ошибка mount")
            if failed is not None:
                failed[point] = message
            else:
                warnings.append(message)
        else:
            mounted.add(point)


def fstab_problems(text, items, failed, resolve=None):
    """Перенесённые разделы, которые не подключатся: нет строки fstab для их точки, строка ведёт на
    другое устройство или mount не прошёл. items: [{"mount", "uuid", "device"}], failed: {точка: текст}."""
    resolve = resolve or resolve_spec
    entries = parse_fstab(text)
    problems = []
    for item in items:
        mount = item.get("mount") or ""
        if not mount.startswith("/"):
            continue
        name = item.get("device") or ("UUID=" + item["uuid"] if item.get("uuid") else "раздел")
        lines = [entry for entry in entries if entry["file"] == mount]
        if not lines:
            problems.append("%s: в /etc/fstab нет строки, %s не подключится при загрузке" % (mount, name))
            continue
        want = resolve("UUID=" + item["uuid"]) if item.get("uuid") else ""
        want = want or _real(item.get("device"))
        if not want:
            problems.append("%s: раздел UUID=%s не найден на цели" % (mount, item.get("uuid")))
            continue
        if not any(resolve(entry["spec"]) == want for entry in lines):
            problems.append("%s: строка /etc/fstab (%s) ведёт не на %s, раздел не подключится при загрузке"
                            % (mount, lines[-1]["spec"], name))
            continue
        if mount in failed:
            problems.append(failed[mount])
    return problems


def finalize(params):
    op = check_op(params.get("op"))
    screen_write("Настройка /etc/fstab и подключение разделов")
    original = read_text("/etc/fstab")
    replace = params.get("replace") or []
    append = params.get("append") or []
    text, warnings = update_target_fstab(original, replace, append, params.get("swaps"))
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
    failed = {}
    mount_points(params.get("mount"), warnings, failed)
    # Итог: каждый заменённый раздел с точкой у цели (или занявший строку точки) и каждая новая точка
    # должны быть в fstab и подключены. Иначе цель получает ошибку, а не «готово».
    checks = [{"mount": item.get("mount") or item.get("bound"), "uuid": item.get("uuid"), "device": item.get("device")}
              for item in replace] + [{"mount": item.get("bound"), "uuid": item.get("uuid")} for item in append]
    problems = fstab_problems(text, checks, failed)
    checked = set(item["mount"] for item in checks if item["mount"])
    warnings += [message for point, message in failed.items() if point not in checked]
    # Перенос закончен (удачные разделы на месте, неудачные возвращены): резервные копии не нужны.
    drop_backups(op)
    if is_true(params.get("unlease", True)):
        unlease(op)
    return {"op": op, "warnings": warnings, "problems": problems, "changed": text != original}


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
        screen_attach(op)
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
    for target in mounts:
        # Подтома, принятые до прерывания потока btrfs, не должны остаться на цели.
        drop_staging(posixpath.join(target, ".dno-clone-recv-" + op))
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


# --- Редактор разделов -----------------------------------------------------------------------
#
# part-apply выполняет очередь операций окна по одной: шаги уже проверены ядром на анализе хоста,
# здесь каждый шаг ещё раз сверяет разметку (номер, начало и размер раздела) и состояние раздела
# (не смонтирован, не swap). Сбой останавливает очередь: выполненные шаги остаются, как в программах
# разметки. Ход - строки STEP_MARK "номер|состояние|текст" (running, done, failed) и PHASE_MARK.

STEP_MARK = "DNOCLONE-STEP|"
EDIT_TYPE_RE = re.compile(r"^([0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}|(0x)?[0-9A-Fa-f]{1,2})$")
EDIT_ATTRS_RE = re.compile(r"^[A-Za-z0-9:,]{0,120}$")
EDIT_FSTYPES = ("ext2", "ext3", "ext4", "xfs", "btrfs", "vfat", "ntfs", "exfat", "swap", "")
# Запас ФС при сжатии: ФС сжимается до размера раздела без запаса, затем растягивается на весь раздел.
EDIT_SHRINK_MARGIN = 16 * MIB


def step_mark(index, state, text=""):
    emit(STEP_MARK, "%d|%s|%s" % (index, state, text))


def edit_type(value):
    value = str(value or "")
    if not EDIT_TYPE_RE.match(value):
        raise OpError("Неверный тип раздела: %s" % value)
    return value.lower().replace("0x", "") if len(value) <= 4 else value.upper()


def edit_disk_bounds(disk, table, sector):
    """Первый и последний байт, доступные разделам диска."""
    total = as_int(read_text("/sys/class/block/%s/size" % posixpath.basename(disk)).strip()) * 512
    if table and table["label"] == "gpt":
        first = (table.get("firstlba") or 34) * sector
        last = ((table.get("lastlba") or (total // sector - 34)) + 1) * sector
    else:
        first, last = sector, total
    return first, last


def edit_table(ctx, disk):
    """Сектор и таблица разделов диска. Пробный прогон диск не меняет, поэтому шаги сверяются с копией
    таблицы, в которой уже учтены предыдущие шаги очереди (ctx["trial"])."""
    trial = ctx.get("trial")
    if trial is None:
        return sector_of(disk)
    if disk not in trial["tables"]:
        trial["tables"][disk] = sector_of(disk)
    return trial["tables"][disk]


def edit_trial_part(ctx, disk, number):
    """Запись раздела в копии таблицы пробного прогона."""
    return next(p for p in edit_table(ctx, disk)[1]["partitions"] if p["number"] == number)


def edit_check_region(ctx, disk, start, size):
    """Место для нового раздела свободно (у dos - вне расширенного раздела); ответ (сектор, таблица)."""
    sector, table = edit_table(ctx, disk)
    if table is None:
        raise OpError("На %s нет таблицы разделов" % disk)
    if start % sector or size % sector or size <= 0:
        raise OpError("Границы раздела не кратны сектору %d" % sector)
    first, last = edit_disk_bounds(disk, table, sector)
    if start < first or start + size > last:
        raise OpError("Место %d МиБ с %d МиБ выходит за пределы %s" % (size // MIB, start // MIB, disk))
    for item in table["partitions"]:
        if table["label"] == "dos" and item["number"] > 4:
            continue
        begin, end = item["start"] * sector, (item["start"] + item["size"]) * sector
        if start < end and begin < start + size:
            raise OpError("Место %d МиБ с %d МиБ на %s занято разделом %s" % (size // MIB, start // MIB, disk,
                                                                            item["node"]))
    return sector, table


def edit_locate(step, ctx):
    """Диск, номер, устройство и запись sfdisk раздела шага; начало и размер сверяются с ожидаемыми."""
    disk = step["disk"]
    ref = str(step.get("ref") or "")
    if ref.startswith("new:"):
        if ref not in ctx["created"]:
            raise OpError("Новый раздел %s не создан" % ref)
        number = ctx["created"][ref]
    else:
        number = as_int(step.get("number"))
    sector, table = edit_table(ctx, disk)
    item = next((p for p in (table or {}).get("partitions") or [] if p["number"] == number), None)
    if item is None:
        raise OpError("Раздела %d на %s нет: разметка изменилась, обновите её" % (number, disk))
    device = item["node"] or partition_path(disk, number)
    if "start" in step and (item["start"] * sector != as_int(step["start"])
                            or item["size"] * sector != as_int(step["size"])):
        raise OpError("Раздел %s изменился после анализа: обновите разметку" % device)
    # Раздел, созданный в пробном прогоне, на диске ещё не существует.
    if not (ctx.get("trial") and device in ctx["trial"]["created"]) and not wait_node(device, 10):
        raise OpError("Нет устройства %s" % device)
    return disk, number, device, sector, table


def edit_fs_matches(step, device, ctx):
    """ФС раздела та же, что видело окно (иначе шаг опирается на устаревший анализ)."""
    expected = step.get("fstype")
    trial = ctx.get("trial") or {"fstypes": {}}
    actual = trial["fstypes"][device] if device in trial["fstypes"] else blkid(device).get("fstype") or ""
    if expected is None:
        return actual
    if actual != expected:
        raise OpError("Файловая система %s изменилась (%s вместо %s): обновите разметку"
                      % (device, actual or "нет", expected or "нет"))
    return actual


def edit_free(device):
    reason = device_busy(device)
    if reason:
        raise OpError(reason + ": сначала отключите его")


def edit_mkfs(device, fstype, label, size, uuid=""):
    """Команда создания ФС (ntfs и exfat - здесь, остальные - как при переносе)."""
    if fstype == "ntfs":
        tool = "mkfs.ntfs" if which("mkfs.ntfs") else "mkntfs"
        return [tool, "-Q", "-F"] + (["-L", safe_label(label, 128)] if label else []) + [device]
    if fstype == "exfat":
        return ["mkfs.exfat"] + (["-n", safe_label(label, 15)] if label else []) + [device]
    return mkfs_command(device, fstype, label, size, fstype == "swap", uuid)


def edit_fstab_specs(info, device):
    """Источники строк fstab, которые означают раздел (по UUID, PARTUUID, метке, имени, пути)."""
    specs = set([device])
    if info.get("uuid"):
        specs |= {"UUID=" + info["uuid"].lower(), "/dev/disk/by-uuid/" + info["uuid"].lower()}
    if info.get("partuuid"):
        specs |= {"PARTUUID=" + info["partuuid"].lower(), "/dev/disk/by-partuuid/" + info["partuuid"].lower()}
    if info.get("label"):
        specs |= {"LABEL=" + info["label"], "/dev/disk/by-label/" + info["label"]}
    return specs


def edit_spec_norm(spec):
    key, sep, value = spec.partition("=")
    if sep and key.upper() in ("UUID", "PARTUUID"):
        return key.upper() + "=" + value.lower()
    if spec.startswith(("/dev/disk/by-uuid/", "/dev/disk/by-partuuid/")):
        return spec.lower()
    return spec


def edit_fstab(ctx, specs, change):
    """Правка строк fstab раздела: change(match) - новая строка или None. Ответ - точки изменённых строк."""
    with SystemFstab(write=True) as path:
        return edit_fstab_at(ctx, specs, change, path) if path else []


def edit_fstab_at(ctx, specs, change, path):
    original = read_text(path)
    if not original:
        return []
    lines = original.splitlines(True)
    points = []
    for index, line in enumerate(lines):
        match = FSTAB_LINE.match(line)
        if not match or match.group(2).startswith("#") or edit_spec_norm(match.group(2)) not in specs:
            continue
        new = change(match)
        if new is not None and new != line:
            lines[index] = new
            points.append(_unescape(match.group(4)))
    if points:
        save_fstab(ctx["op"], original, "".join(lines), "dno-part", path)
    return points


def edit_fstab_comment(ctx, info, device):
    """Строки fstab удаляемого раздела закомментированы: иначе загрузка остановилась бы на нём."""
    points = edit_fstab(ctx, edit_fstab_specs(info, device), lambda m: "# dno-part %s: %s" % (ctx["op"], m.group(0)))
    if points:
        ctx.setdefault("dropped_points", []).extend(points)
        ctx["notes"].append("Строки /etc/fstab удалённого %s закомментированы: %s" % (device, ", ".join(points)))


def edit_fstab_spec(ctx, info, device, key, old, new):
    """Строки fstab, где раздел указан по UUID или метке, получают новое значение."""
    if not old or not new or old == new:
        return
    specs = {edit_spec_norm("%s=%s" % (key, old))}
    if key == "UUID":
        specs.add("/dev/disk/by-uuid/" + old.lower())

    def change(match):
        spec = match.group(2)
        value = ("/dev/disk/by-uuid/" + new) if spec.startswith("/dev/disk/") else "%s=%s" % (key, new)
        return "".join((match.group(1), value)) + match.group(0)[len(match.group(1)) + len(spec):]

    points = edit_fstab(ctx, specs, change)
    if points:
        ctx["notes"].append("В /etc/fstab для %s (%s) новый %s" % (device, ", ".join(points), key))


def edit_fstab_retype(ctx, info, device, fstype):
    """После форматирования в другую ФС с тем же UUID строка fstab получает новый тип и обычные параметры."""
    options, passes = fstab_options(fstype)

    def change(match):
        if match.group(6) == fstype:
            return None
        if fstype == "swap":
            return "".join(match.group(1, 2, 3)) + "none" + match.group(5) + "swap" + match.group(7) + "defaults 0 0\n"
        return "".join(match.group(1, 2, 3, 4, 5)) + fstype + match.group(7) + options + " " + passes + "\n"

    points = edit_fstab(ctx, edit_fstab_specs(info, device), change)
    if points:
        ctx["notes"].append("В /etc/fstab для %s тип ФС теперь %s" % (", ".join(points), fstype))


def edit_resize_fs_grow(fstype, device, ctx):
    """Растянуть ФС на весь раздел (смонтированную - на месте, иначе с временным монтированием, где нужно)."""
    if fstype in EXT:
        if not mount_of_device(device):
            result = run(["e2fsck", "-f", "-y", device], timeout=7200, check=False)
            if result.returncode >= 4:
                raise OpError("e2fsck %s: код %d" % (device, result.returncode))
        run(["resize2fs", device], timeout=7200)
    elif fstype in ("xfs", "btrfs"):
        mount = mount_of_device(device)
        temp = None
        try:
            if not mount:
                temp = TempMount(device, posixpath.join(op_dir(ctx["op"]), "grow"),
                                 "rw" + (",subvolid=5" if fstype == "btrfs" else ""), fstype)
                mount = temp.__enter__()
            if fstype == "xfs":
                run(["xfs_growfs", mount], timeout=3600)
            else:
                show = run(["btrfs", "filesystem", "show", mount], timeout=60).stdout
                devids = re.findall(r"^\s*devid\s+(\d+)", show, re.M)
                if len(devids) != 1:
                    raise OpError("btrfs на нескольких устройствах")
                run(["btrfs", "filesystem", "resize", "%s:max" % devids[0], mount], timeout=3600)
        finally:
            if temp is not None:
                temp.close()
    elif fstype == "ntfs":
        run(["ntfsresize", "-f", device], stdin="y\n", timeout=7200)
    elif fstype == "swap":
        info = blkid(device)
        run(edit_mkfs(device, "swap", info.get("label") or "", 0, info.get("uuid") or ""), timeout=600)
    elif fstype:
        raise OpError("ФС %s нельзя увеличить" % fstype)


def edit_resize(step, ctx, dry):
    disk, number, device, sector, _table = edit_locate(step, ctx)
    fstype = edit_fs_matches(step, device, ctx)
    start, size = as_int(step["start"]), as_int(step["size"])
    new_start, new_size = as_int(step["new_start"]), as_int(step["new_size"])
    no_tell = ctx["no_tell"]
    if new_start % sector or new_size % sector or new_size <= 0:
        raise OpError("Новые границы %s не кратны сектору" % device)
    commands = ctx["commands"]
    current = size
    if new_size < size:
        phase("Уменьшение %s" % device)
        fake = {"device": device, "disk": disk, "number": number, "size": new_size, "unmount": []}
        if dry and device in ctx["trial"]["created"]:
            # Раздела ещё нет на диске: занятость устройства проверять не на чем.
            commands.append("sfdisk -N %d %s <<< ', %d'" % (number, disk, new_size // sector))
        elif fstype in EXT:
            commands.extend(shrink_ext(fake, no_tell, dry, {"notes": ctx["notes"], "op": ctx["op"]}))
        elif fstype == "btrfs":
            commands.extend(shrink_btrfs(fake, no_tell, dry, {"op": ctx["op"]}))
        elif fstype == "ntfs":
            commands += ["ntfsresize -f -s %d %s" % (new_size - EDIT_SHRINK_MARGIN, device),
                         "sfdisk -N %d %s <<< ', %d'" % (number, disk, new_size // sector), "ntfsresize -f %s" % device]
            if not dry:
                edit_free(device)
                run(["ntfsresize", "-f", "-s", str(new_size - EDIT_SHRINK_MARGIN), device], stdin="y\n", timeout=7200)
                resize_partition(disk, number, device, new_size, no_tell)
                run(["ntfsresize", "-f", device], stdin="y\n", timeout=7200)
        elif fstype in ("swap", ""):
            commands.append("sfdisk -N %d %s <<< ', %d'" % (number, disk, new_size // sector))
            if not dry:
                edit_free(device)
                resize_partition(disk, number, device, new_size, no_tell)
                if fstype == "swap":
                    edit_resize_fs_grow("swap", device, ctx)
        else:
            raise OpError("ФС %s нельзя уменьшить" % fstype)
        current = new_size
    if new_start != start:
        phase("Перемещение %s" % device)
        commands.append("sfdisk --move-data -N %d %s <<< '%d, %d'" % (number, disk, new_start // sector,
                                                                     current // sector))
        if not dry:
            edit_free(device)
            help_text = run(["sfdisk", "--help"], timeout=30, check=False).stdout
            if "--move-data" not in help_text:
                raise OpError("sfdisk на хосте не умеет перемещать данные (нужен util-linux 2.30 и новее)")
            with DiskLock(disk):
                run(["sfdisk", "--quiet", "--move-data", "-N", str(number), disk],
                    stdin="%d, %d\n" % (new_start // sector, current // sector), timeout=86400)
                run(["partx", "-u", "--nr", str(number), disk], timeout=60, check=False)
            settle()
            actual = as_int(read_text("/sys/class/block/%s/start" % posixpath.basename(device)).strip()) * 512
            if actual != new_start:
                raise OpError("Ядро не увидело новое начало %s: перезагрузите хост перед дальнейшей работой" % device)
    if new_size > current:
        phase("Увеличение %s" % device)
        commands.append("sfdisk -N %d %s <<< ', %d'" % (number, disk, new_size // sector))
        if fstype:
            commands.append({"ext2": "resize2fs", "ext3": "resize2fs", "ext4": "resize2fs", "xfs": "xfs_growfs",
                             "btrfs": "btrfs filesystem resize max", "ntfs": "ntfsresize -f",
                             "swap": "mkswap"}.get(fstype, fstype) + " " + device)
        if not dry:
            if fstype == "swap":
                edit_free(device)
            resize_partition(disk, number, device, new_size, no_tell)
            edit_resize_fs_grow(fstype, device, ctx)
    if dry:
        edit_trial_part(ctx, disk, number).update(start=new_start // sector, size=new_size // sector)
    else:
        settle()


def edit_create(step, ctx, dry):
    disk = step["disk"]
    start, size = as_int(step["start"]), as_int(step["size"])
    kind = edit_type(step.get("type"))
    fstype = step.get("fstype") or ""
    if fstype not in EDIT_FSTYPES:
        raise OpError("Неподдерживаемая ФС: %s" % fstype)
    name = re.sub(r"[\"',\\]", "", str(step.get("name") or ""))[:36]
    line = "start=%d, size=%d, type=%s" % (start // 512, size // 512, kind)
    ctx["commands"].append("sfdisk --append %s <<< 'start=%dMiB, size=%dMiB, type=%s'" % (disk, start // MIB,
                                                                                        size // MIB, kind))
    if fstype:
        ctx["commands"].append(" ".join(edit_mkfs("<новый раздел>", fstype, step.get("label") or "", size)))
    if dry:
        sector, table = edit_check_region(ctx, disk, start, size)
        used = set(p["number"] for p in table["partitions"])
        number = next(n for n in range(1, len(used) + 2) if n not in used)
        device = partition_path(disk, number)
        table["partitions"].append({"node": device, "number": number, "start": start // sector, "size": size // sector})
        ctx["created"]["new:" + str(step.get("id") or "")] = number
        ctx["trial"]["created"].add(device)
        ctx["trial"]["fstypes"][device] = fstype
        return
    phase("Новый раздел на %s" % disk)
    with DiskLock(disk):
        sector, table = edit_check_region(ctx, disk, start, size)
        line = "start=%d, size=%d, type=%s" % (start // sector, size // sector, kind)
        if table["label"] == "gpt" and name:
            line += ', name="%s"' % name
        before = set(p["number"] for p in table["partitions"])
        run(sfdisk_base(ctx["no_tell"]) + ["--quiet", "--append", disk], stdin=line + "\n", timeout=120)
        after = sfdisk_table(disk)
        numbers = sorted(set(p["number"] for p in (after or {}).get("partitions") or []) - before)
        if len(numbers) != 1:
            raise OpError("Не удалось найти новый раздел на %s" % disk)
        number = numbers[0]
        run(["partx", "-a", "--nr", str(number), disk], timeout=60, check=False)
    settle()
    ctx["created"]["new:" + str(step.get("id") or "")] = number
    device = partition_path(disk, number)
    if not wait_node(device):
        raise OpError("Ядро не увидело новый раздел %s: перезагрузите хост" % device)
    # Старые подписи на месте нового раздела не должны путать blkid и mount.
    run(["wipefs", "-a", device], timeout=120, check=False)
    if fstype:
        phase("Файловая система на %s" % device)
        run(edit_mkfs(device, fstype, step.get("label") or "", size), timeout=1800)
        settle()
    ctx["notes"].append("Создан раздел %s" % device)


# --- resume= загрузчика: ссылка на раздел подкачки ------------------------------------------------

RESUME_FILES = ("boot/grub2/grub.cfg", "boot/grub/grub.cfg", "etc/default/grub", "etc/kernel/cmdline",
                "boot/grub2/grubenv", "boot/grub/grubenv")


class SystemBoot:
    """Корень системы с /boot для правки настроек загрузки: на работающей системе - "/", в агенте корень
    и отдельный /boot подключаются на время; пусто - корень недоступен."""

    def __init__(self):
        self.fstab = SystemFstab(write=True)
        self.boot = ""

    def __enter__(self):
        path = self.fstab.__enter__()
        if not path:
            return ""
        root = posixpath.dirname(posixpath.dirname(path))
        if agent_config() is not None:
            entry = next((e for e in parse_fstab(read_text(path)) if e["file"].rstrip("/") == "/boot"), None)
            device = resolve_spec(entry["spec"]) if entry else None
            if device:
                target = root + "/boot"
                command = ["mount", "-t", entry["vfstype"], device, target]
                if run(command, timeout=120, check=False).returncode == 0:
                    self.boot = target
        return root

    def __exit__(self, *exc):
        if self.boot:
            run(["umount", self.boot], timeout=120, check=False)
        self.fstab.__exit__(*exc)


def resume_pattern(info, device):
    """Аргумент resume= (и resume_offset=) с этим разделом: по UUID, PARTUUID или пути."""
    names = [re.escape(device)]
    if info.get("uuid"):
        uuid = re.escape(info["uuid"])
        names += ["UUID=" + uuid, "/dev/disk/by-uuid/" + uuid]
    if info.get("partuuid"):
        partuuid = re.escape(info["partuuid"])
        names += ["PARTUUID=" + partuuid, "/dev/disk/by-partuuid/" + partuuid]
    return re.compile(r"(?<![\w-])resume=(?:%s)(?![\w-])(?:[ \t]+resume_offset=\S+)?" % "|".join(names), re.I)


def resume_edit(text, pattern, new, name):
    """Новый текст файла: в /etc/default/grub ссылка убирается (10_linux сам допишет новую подкачку),
    в готовых настройках загрузки заменяется на noresume (initramfs мог запомнить resume=)."""
    if new:
        return pattern.sub("resume=UUID=" + new, text)
    if name == "etc/default/grub":
        return re.sub(r"[ \t]{2,}", " ", pattern.sub("", text))
    return pattern.sub("noresume", text)


def edit_boot_resume(ctx, info, device, new=""):
    """Раздел подкачки удалён или получил другой UUID: resume= загрузчика с ним иначе остановит загрузку
    (initramfs ждёт устройство без срока)."""
    if (info.get("fstype") or "") != "swap":
        return
    pattern = resume_pattern(info, device)
    changed = []
    with SystemBoot() as root:
        if not root:
            ctx["notes"].append("Корень системы недоступен: проверьте resume= в настройках загрузчика вручную")
            return
        names = list(RESUME_FILES)
        entries = posixpath.join(root, "boot/loader/entries")
        if os.path.isdir(entries):
            names += ["boot/loader/entries/" + n for n in sorted(os.listdir(entries)) if n.endswith(".conf")]
        for name in names:
            path = posixpath.join(root, name)
            if not os.path.isfile(path) or os.path.islink(path):
                continue
            text = read_text(path)
            if not pattern.search(text):
                continue
            new_text = resume_edit(text, pattern, new, name)
            if name.endswith("grubenv"):
                # Блок окружения GRUB - ровно 1024 байта: длина сохраняется заполнителем #.
                size = os.path.getsize(path)
                body = new_text.rstrip("#")
                new_text = body + "#" * max(0, size - len(body.encode("utf-8")))
            backup = "%s.dno-part-%s" % (path, ctx["op"])
            if not os.path.exists(backup):
                with open(backup, "w", encoding="utf-8") as handle:
                    handle.write(text)
            with open(path, "w", encoding="utf-8", newline="") as handle:
                handle.write(new_text)
            changed.append("/" + name)
    if changed:
        ctx["notes"].append("resume= с %s %s: %s" % (device, "заменён на новый UUID" if new else "убран из загрузки",
                                                     ", ".join(changed)))


def edit_delete(step, ctx, dry):
    disk, number, device, _sector, table = edit_locate(step, ctx)
    ctx["commands"].append("sfdisk --delete %s %d" % (disk, number))
    if dry:
        table["partitions"].remove(edit_trial_part(ctx, disk, number))
        ctx["trial"]["created"].discard(device)
        ctx["trial"]["fstypes"].pop(device, None)
        return
    edit_free(device)
    info = blkid(device)
    if is_true(step.get("fstab")):
        edit_fstab_comment(ctx, info, device)
    edit_boot_resume(ctx, info, device)
    phase("Удаление %s" % device)
    with DiskLock(disk):
        run(sfdisk_base(ctx["no_tell"]) + ["--quiet", "--delete", disk, str(number)], timeout=120)
        run(["partx", "-d", "--nr", str(number), disk], timeout=60, check=False)
    settle()


def edit_format(step, ctx, dry):
    disk, number, device, _sector, _table = edit_locate(step, ctx)
    fstype = step.get("new_fstype") or ""
    if fstype not in EDIT_FSTYPES:
        raise OpError("Неподдерживаемая ФС: %s" % fstype)
    keep = step.get("keep_uuid") or ""
    ctx["commands"].append("wipefs -a %s" % device)
    if fstype:
        ctx["commands"].append(" ".join(edit_mkfs(device, fstype, step.get("label") or "", as_int(step["size"]), keep)))
    if dry:
        ctx["trial"]["fstypes"][device] = fstype
        return
    edit_free(device)
    info = blkid(device)
    phase("Форматирование %s" % device)
    run(["wipefs", "-a", device], timeout=120)
    if fstype:
        run(edit_mkfs(device, fstype, step.get("label") or "", as_int(step["size"]), keep), timeout=3600)
    settle()
    if info.get("fstype") == "swap":
        now = blkid(device)
        same = fstype == "swap" and now.get("uuid", "").lower() == (info.get("uuid") or "").lower()
        if not same:
            edit_boot_resume(ctx, info, device, now.get("uuid", "") if fstype == "swap" else "")
    if keep and fstype and blkid(device).get("uuid", "").lower() == keep.lower():
        if info.get("fstype") != fstype:
            edit_fstab_retype(ctx, info, device, fstype)
    elif info.get("uuid") and is_true(step.get("fstab")):
        ctx["notes"].append("У %s новый UUID: строка /etc/fstab с прежним UUID больше не подключит его" % device)


def edit_label(step, ctx, dry):
    disk, number, device, _sector, _table = edit_locate(step, ctx)
    fstype = edit_fs_matches(step, device, ctx)
    label = str(step.get("label") or "")
    mount = mount_of_device(device)
    if fstype in EXT:
        command = ["e2label", device, safe_label(label, 16)] if which("e2label") else \
            ["tune2fs", "-L", safe_label(label, 16), device]
    elif fstype == "btrfs":
        command = ["btrfs", "filesystem", "label", mount or device, safe_label(label, 255)]
    elif fstype == "xfs":
        command = ["xfs_admin", "-L", safe_label(label, 12) or "--", device]
    elif fstype == "vfat":
        command = ["fatlabel", device, safe_label(label, 11, True)] if label else ["fatlabel", "-r", device]
    elif fstype == "ntfs":
        command = ["ntfslabel", device, safe_label(label, 128)]
    elif fstype == "exfat":
        command = ["exfatlabel", device, safe_label(label, 15)]
    elif fstype == "swap":
        command = ["swaplabel", "-L", safe_label(label, 15), device]
    else:
        raise OpError("У ФС %s метку изменить нельзя" % (fstype or "без имени"))
    ctx["commands"].append(" ".join(command))
    if dry:
        return
    if fstype in ("xfs", "vfat", "ntfs", "exfat", "swap"):
        edit_free(device)
    old = blkid(device).get("label") or ""
    phase("Метка %s" % device)
    run(command, timeout=600)
    settle()
    edit_fstab_spec(ctx, {}, device, "LABEL", old, blkid(device).get("label") or "")


def edit_uuid(step, ctx, dry):
    disk, number, device, _sector, _table = edit_locate(step, ctx)
    fstype = edit_fs_matches(step, device, ctx)
    if fstype in EXT:
        command = ["tune2fs", "-U", "random", device]
    elif fstype == "xfs":
        command = ["xfs_admin", "-U", "generate", device]
    elif fstype == "btrfs":
        command = ["btrfstune", "-f", "-u", device]
    elif fstype == "swap":
        import uuid as uuidlib

        command = ["swaplabel", "-U", str(uuidlib.uuid4()), device]
    elif fstype == "ntfs":
        command = ["ntfslabel", "--new-serial", device]
    else:
        raise OpError("У ФС %s UUID изменить нельзя" % (fstype or "без имени"))
    ctx["commands"].append(" ".join(command))
    if dry:
        return
    edit_free(device)
    before = blkid(device)
    old = before.get("uuid") or ""
    if fstype in EXT:
        result = run(["e2fsck", "-f", "-p", device], timeout=3600, check=False)
        if result.returncode >= 4:
            raise OpError("e2fsck %s: код %d" % (device, result.returncode))
    phase("Новый UUID %s" % device)
    run(command, timeout=3600, stdin="y\n")
    settle()
    edit_fstab_spec(ctx, {}, device, "UUID", old, blkid(device).get("uuid") or "")
    edit_boot_resume(ctx, before, device, blkid(device).get("uuid") or "")


def edit_check(step, ctx, dry):
    disk, number, device, _sector, _table = edit_locate(step, ctx)
    fstype = edit_fs_matches(step, device, ctx)
    commands = {
        "ext2": [["e2fsck", "-f", "-y", "-v", device], ["resize2fs", device]],
        "ext3": [["e2fsck", "-f", "-y", "-v", device], ["resize2fs", device]],
        "ext4": [["e2fsck", "-f", "-y", "-v", device], ["resize2fs", device]],
        "xfs": [["xfs_repair", device]],
        "btrfs": [["btrfs", "check", "--readonly", device]],
        "vfat": [["fsck.vfat" if which("fsck.vfat") else "fsck.fat", "-a", "-w", device]],
        "ntfs": [["ntfsfix", device]],
        "exfat": [["fsck.exfat", "-y", device]],
    }.get(fstype)
    if not commands:
        raise OpError("ФС %s не проверяется" % (fstype or "без имени"))
    ctx["commands"].extend(" ".join(c) for c in commands)
    if dry:
        return
    edit_free(device)
    phase("Проверка %s" % device)
    for command in commands:
        result = run(command, timeout=86400, check=False)
        code = result.returncode
        # e2fsck: 1 - исправлено, 2 - исправлено, нужна перезагрузка; fsck.vfat: 1 - исправлено.
        if (fstype in EXT and command[0] == "e2fsck" and code >= 4) or (command[0] != "e2fsck" and code != 0
                                                                        and not (fstype == "vfat" and code == 1)):
            tail = (result.stdout or result.stderr or "").strip().splitlines()
            raise OpError("%s %s: код %d %s" % (command[0], device, code, tail[-1] if tail else ""))
        if command[0] == "e2fsck" and code in (1, 2):
            ctx["notes"].append("e2fsck исправил ошибки на %s" % device)


def edit_table_attr(step, ctx, dry):
    """Имя, тип или флаги раздела в таблице: данные раздела не меняются."""
    disk, number, device, _sector, table = edit_locate(step, ctx)
    kind = step["do"]
    base = sfdisk_base(ctx["no_tell"])
    if kind == "name":
        name = re.sub(r"[\"\\]", "", str(step.get("name") or ""))[:36]
        command = base + ["--part-label", disk, str(number), name]
    elif kind == "type":
        command = base + ["--part-type", disk, str(number), edit_type(step.get("type"))]
    elif table and table["label"] == "dos":
        numbers = [str(as_int(n)) for n in step.get("boot_numbers") or [] if as_int(n)]
        command = base + ["--activate", disk] + (numbers or ["-"])
    else:
        attrs = str(step.get("attrs") or "")
        if not EDIT_ATTRS_RE.match(attrs):
            raise OpError("Неверные флаги раздела: %s" % attrs)
        command = base + ["--part-attrs", disk, str(number), attrs]
    ctx["commands"].append(" ".join(command))
    if dry:
        return
    phase("Таблица разделов %s" % disk)
    with DiskLock(disk):
        run(command, timeout=120)
    if which("udevadm"):
        run(["udevadm", "trigger", "--action=change", device], timeout=60, check=False)
    settle()


def edit_new_table(step, ctx, dry):
    disk = step["disk"]
    label = "gpt" if step.get("label") == "gpt" else "dos"
    ctx["commands"].append("sfdisk --wipe always %s <<< 'label: %s'" % (disk, label))
    if dry:
        sector, _table = edit_table(ctx, disk)
        ctx["trial"]["tables"][disk] = (sector, {"label": label, "partitions": []})
        return
    for node in lsblk_nodes():
        if node["parent"] == disk and node["type"] == "part":
            edit_free(node["path"])
    reason = device_busy(disk)
    if reason:
        raise OpError("Диск %s используется целиком: %s" % (disk, reason))
    phase("Новая таблица %s на %s" % (label.upper() if label == "gpt" else "MBR", disk))
    with DiskLock(disk):
        run(["sfdisk", "--quiet", "--wipe", "always", disk], stdin="label: %s\n" % label, timeout=120)
    run(["partx", "-d", disk], timeout=60, check=False)
    settle()


# Перенос папки системы на раздел (только в режиме обслуживания: система не загружена).
MOVE_FSTYPES = ("ext2", "ext3", "ext4", "xfs", "btrfs")
MOVE_POINT_RE = re.compile(r"^(/[A-Za-z0-9_][A-Za-z0-9._+-]*)+$")
MOVE_MARGIN = 64 * MIB


def human_size(value):
    for unit, size in (("ГиБ", 1024 * MIB), ("МиБ", MIB)):
        if value >= size:
            return "%.1f %s" % (value / size, unit)
    return "%d КиБ" % (value // 1024)


MOVE_BROKEN = (5, 74, 117)  # EIO, EBADMSG (контрольная сумма ext4), EUCLEAN (повреждение)


def move_tree_stats(top, skip_top=(), source=""):
    """Число записей, байты обычных файлов и занятое место дерева (без перехода на другие ФС).
    Ошибка чтения - OpError с путями; повреждённая ФС - совет проверить её."""
    count = size = blocks = 0
    errors = []
    device = os.lstat(top).st_dev

    def failed(error):
        errors.append(error)

    for root, dirs, files in os.walk(top, onerror=failed):
        if root == top and skip_top:
            dirs[:] = [d for d in dirs if d not in skip_top]
            files = [f for f in files if f not in skip_top]
        keep = []
        for name in dirs + files:
            try:
                info = os.lstat(os.path.join(root, name))
            except OSError as error:
                failed(error)
                continue
            count += 1
            if statmod.S_ISDIR(info.st_mode):
                if info.st_dev == device and name in dirs:
                    keep.append(name)
                continue
            blocks += getattr(info, "st_blocks", 0) * 512
            if statmod.S_ISREG(info.st_mode):
                size += info.st_size
        dirs[:] = keep
        if len(errors) >= 20:
            break
    if errors:
        paths = ", ".join("%s (%s)" % (e.filename or "?", e.strerror or e) for e in errors[:3])
        if any(e.errno in MOVE_BROKEN for e in errors):
            raise OpError("Файловая система %s повреждена, файлы не читаются: %s. Проверьте ФС раздела "
                          "(«Проверить ФС» в режиме обслуживания) и повторите перенос" % (source or top, paths))
        raise OpError("Не читаются файлы: %s" % paths)
    return count, size, blocks


def move_mount(device, fstype, options, target, ctx):
    os.makedirs(target, 0o700, exist_ok=True)
    command = ["mount", "-t", fstype] + (["-o", ",".join(options)] if options else []) + [device, target]
    run(command, timeout=300)
    ctx.setdefault("move_mounts", []).append(target)


def move_unmount(ctx):
    for target in reversed(ctx.pop("move_mounts", [])):
        run(["umount", target], timeout=300, check=False)


def move_copy(src, dst, total):
    """Копия с владельцами, правами, жёсткими ссылками, ACL и xattr; ход - по занятому месту цели."""
    if which("rsync"):
        command = ["rsync", "-aHAXS", "--numeric-ids", src + "/", dst + "/"]
    else:
        command = ["cp", "-a", "--sparse=auto", src + "/.", dst + "/"]
    base = os.statvfs(dst)
    start = (base.f_blocks - base.f_bfree) * base.f_frsize
    log = open(os.path.join(posixpath.dirname(dst), "copy.log"), "w+")
    try:
        proc = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        while proc.poll() is None:
            time.sleep(5)
            info = os.statvfs(dst)
            done = max(0, (info.f_blocks - info.f_bfree) * info.f_frsize - start)
            phase("Копирование: %s из %s" % (human_size(done), human_size(total)))
        log.seek(0)
        tail = log.read().strip().splitlines()[-3:]
    finally:
        log.close()
    if proc.returncode != 0:
        raise OpError("%s: код %d %s" % (command[0], proc.returncode, " ".join(tail)))
    return " ".join(command)


def move_dropped_point(text, point):
    """Строка /etc/fstab точки, закомментированная редактором (её раздел удалён): данных папки на корне нет."""
    for line in text.splitlines():
        match = re.match(r"^#\s*dno-part [^:]*:\s*(.*)$", line)
        if match:
            file_ = fstab_line_file(match.group(1)).rstrip("/")
            if file_ and (point == file_ or point.startswith(file_ + "/")):
                return file_
    return ""


def edit_move(step, ctx, dry):
    """Папка системы переносится на раздел: копия, сверка, строка /etc/fstab, прежняя папка - в сторону."""
    disk, number, device, _sector, _table = edit_locate(step, ctx)
    point = str(step.get("point") or "").rstrip("/")
    if not MOVE_POINT_RE.match(point) or ".." in point.split("/"):
        raise OpError("Неверная папка: %s" % point)
    remove_old = is_true(step.get("remove_old"))
    ctx["commands"].append("копирование %s на %s, строка /etc/fstab, прежняя папка - %s"
                           % (point, device, "удалить" if remove_old else point + ".dno-old"))
    if dry:
        return
    if agent_config() is None:
        raise OpError("Перенос папки выполняется только в режиме обслуживания")
    fstype = edit_fs_matches(step, device, ctx)
    if fstype not in MOVE_FSTYPES:
        raise OpError("На %s ФС %s: нужна %s" % (device, fstype or "нет", ", ".join(MOVE_FSTYPES)))
    edit_free(device)
    uuid = blkid(device).get("uuid") or ""
    if not uuid:
        raise OpError("У ФС %s нет UUID" % device)
    work = os.path.join(op_dir(ctx["op"]), "move-%d" % as_int(step.get("index")))
    try:
        system = SystemFstab(write=True)
        with system as fstab_path:
            if not fstab_path:
                raise OpError("Корень системы не подключается, /etc/fstab недоступен: %s" % system.error)
            original = read_text(fstab_path)
            entries = parse_fstab(original)
            own = next((e for e in entries if e["file"].rstrip("/") == point), None)
            holder = None
            if own is None:
                parents = [e for e in entries if e["file"] == "/" or point.startswith(e["file"].rstrip("/") + "/")]
                holder = max(parents, key=lambda e: len(e["file"]), default=None)
                if holder is None:
                    raise OpError("В /etc/fstab нет раздела, на котором лежит %s" % point)
            dropped = [p for p in ctx.get("dropped_points", [])
                       if p.startswith("/") and (point == p.rstrip("/") or point.startswith(p.rstrip("/") + "/"))]
            if own is None and not dropped:
                gone = move_dropped_point(original, point)
                dropped = [gone] if gone else []
            if dropped:
                raise OpError("Данные %s лежали на отдельном разделе, его строка /etc/fstab закомментирована (раздел "
                              "удалён): на корне осталась только пустая папка точки подключения. Система не изменена"
                              % dropped[0])
            entry = own or holder
            source = resolve_spec(entry["spec"])
            if not source:
                raise OpError("Нет устройства %s (строка /etc/fstab для %s)" % (entry["spec"], entry["file"]))
            if os.path.realpath(source) == os.path.realpath(device):
                raise OpError("%s уже лежит на %s" % (point, device))
            subvol = [o for o in entry["options"].split(",") if o.startswith(("subvol=", "subvolid="))]
            if holder is not None and holder["file"] == "/":
                src = AGENT_SYSROOT + point
            else:
                move_mount(source, entry["vfstype"], subvol, os.path.join(work, "src"), ctx)
                src = os.path.join(work, "src") + ("" if own else point[len(holder["file"].rstrip("/")):])
            if os.path.islink(src) or not os.path.isdir(src):
                raise OpError("Папки %s нет в системе" % point)
            if not [n for n in os.listdir(src) if n != "lost+found"]:
                raise OpError("Папка %s пуста: переносить нечего. Если её данные лежали на отдельном разделе, "
                              "этот раздел удалён или отформатирован. Система не изменена" % point)
            dst = os.path.join(work, "dst")
            move_mount(device, fstype, [], dst, ctx)
            extra = [n for n in os.listdir(dst) if n != "lost+found"]
            if extra:
                raise OpError("На %s уже есть файлы (%s): перенос идёт только на пустой раздел"
                              % (device, ", ".join(sorted(extra)[:3])))
            phase("Подсчёт файлов %s" % point)
            count, size, blocks = move_tree_stats(src, source=source)
            info = os.statvfs(dst)
            free = info.f_bavail * info.f_frsize
            need = blocks + blocks // 20 + MOVE_MARGIN
            if need > free:
                raise OpError("На %s не хватает места: нужно %s, свободно %s" % (device, human_size(need), human_size(free)))
            ctx["commands"].append(move_copy(src, dst, blocks))
            phase("Сверка копии %s" % point)
            had_lost = os.path.exists(os.path.join(src, "lost+found"))
            copied = move_tree_stats(dst, () if had_lost else ("lost+found",))
            if copied[:2] != (count, size):
                raise OpError("Копия не совпала: в %s %d записей и %s, на %s %d и %s; система не изменена"
                              % (point, count, human_size(size), device, copied[0], human_size(copied[1])))
            top = os.lstat(src)
            os.chown(dst, top.st_uid, top.st_gid)
            os.chmod(dst, statmod.S_IMODE(top.st_mode))
            run(["sync"], timeout=600, check=False)
            # fstab: прежняя строка точки закомментирована, новая - после неё или в конце.
            options, passes = fstab_options(fstype)
            line = "UUID=%s %s %s %s %s\n" % (uuid, point, fstype, options, passes)
            lines = original.splitlines(True)
            if lines and not lines[-1].endswith("\n"):
                lines[-1] += "\n"
            if own is not None:
                for index, text in enumerate(lines):
                    if fstab_line_file(text).rstrip("/") == point:
                        lines[index] = "# dno-part %s: %s" % (ctx["op"], text)
                        lines.insert(index + 1, line)
                        break
            else:
                lines.append(line)
            save_fstab(ctx["op"], original, "".join(lines), "dno-part", fstab_path)
            ctx["notes"].append("%s перенесена на %s: %d записей, %s; строка /etc/fstab: UUID=%s"
                                % (point, device, count, human_size(size), uuid))
            if own is not None:
                ctx["notes"].append("Прежние данные %s остались на %s" % (point, source))
            elif remove_old:
                phase("Удаление прежней папки %s" % point)
                for name in os.listdir(src):
                    path = os.path.join(src, name)
                    if os.path.isdir(path) and not os.path.islink(path):
                        shutil.rmtree(path, ignore_errors=True)
                    else:
                        try:
                            os.unlink(path)
                        except OSError:
                            pass
                left = os.listdir(src)
                ctx["notes"].append("Прежняя папка %s очищена%s" % (
                    point, "" if not left else " не полностью (осталось %d записей)" % len(left)))
            else:
                old = src + ".dno-old"
                suffix = 1
                while os.path.lexists(old):
                    suffix += 1
                    old = "%s.dno-old%d" % (src, suffix)
                os.rename(src, old)
                os.mkdir(src)
                os.chown(src, top.st_uid, top.st_gid)
                os.chmod(src, statmod.S_IMODE(top.st_mode))
                ctx["notes"].append("Прежняя папка лежит рядом: %s (удалите её, когда проверите перенос)"
                                    % (point + old[len(src):]))
            move_unmount(ctx)
    finally:
        move_unmount(ctx)


EDIT_STEPS = {
    "table": edit_new_table, "create": edit_create, "delete": edit_delete, "resize": edit_resize,
    "format": edit_format, "label": edit_label, "uuid": edit_uuid, "check": edit_check,
    "name": edit_table_attr, "type": edit_table_attr, "flags": edit_table_attr, "move": edit_move,
}


def edit_released(step, ctx, dry, handler):
    """Шаг очереди; смонтированный раздел шага (step["release"] - его точки при анализе) отключается
    на время шага: сеансы, службы пользователей и программы на нём завершаются, после шага (и при
    сбое) точки подключаются обратно. Удалённый раздел и ФС без прежней строки /etc/fstab
    (новый UUID) не подключаются."""
    points = [str(p) for p in step.get("release") or [] if str(p).startswith("/")]
    if not points:
        handler(step, ctx, dry)
        return
    device = str(step.get("device") or "")
    if not node_majmin(device):
        raise OpError("Нет устройства %s" % device)
    live = {"notes": ctx["notes"], "remount": []}
    ctx["commands"].extend(unmount_live(device, points, dry, live))
    if dry:
        handler(step, ctx, dry)
        return
    done = False
    try:
        handler(step, ctx, dry)
        done = True
    finally:
        back = [] if done and (step.get("do") == "delete" or (step.get("do") == "format" and not step.get("keep_uuid"))) \
            else points
        again = sorted(set(back) | set(live["remount"]), key=lambda t: (t.count("/"), t))
        if again:
            phase("Подключение %s" % ", ".join(again))
            ctx["notes"].extend(remount_points(again, device if not done or step.get("do") != "delete" else ""))
        elif done:
            ctx["notes"].append("%s отключён: раздел %s" % (", ".join(points), "удалён" if step.get("do") == "delete"
                                                               else "получил новую ФС без строки /etc/fstab"))
        restore_display(ctx["notes"])


def part_apply(params):
    """Очередь операций редактора разделов; ответ - выполненные шаги, команды и заметки.

    Пробный прогон (dry_run) проверяет очередь целиком, ничего не меняя: trial - разметка после уже
    проверенных шагов (таблицы дисков, ФС разделов, разделы, которых на диске ещё нет)."""
    op = check_op(params.get("op"))
    dry = is_true(params.get("dry_run"))
    steps = params.get("steps") or []
    ctx = {"op": op, "created": {}, "notes": [], "commands": [], "no_tell": sfdisk_no_tell() if which("sfdisk") else False,
           "trial": {"tables": {}, "fstypes": {}, "created": set()} if dry else None}
    done = []
    try:
        if not dry:
            os.makedirs(op_dir(op), 0o700, exist_ok=True)
        for step in steps:
            index = as_int(step.get("index"))
            handler = EDIT_STEPS.get(step.get("do"))
            if handler is None:
                raise OpError("Неизвестная операция: %s" % step.get("do"))
            step_mark(index, "running", step.get("text") or "")
            try:
                edit_released(step, ctx, dry, handler)
            except OpError as error:
                step_mark(index, "failed", str(error))
                raise
            except Exception as error:  # noqa: BLE001 - причина уходит окну одной строкой
                step_mark(index, "failed", "%s: %s" % (type(error).__name__, error))
                raise
            step_mark(index, "done")
            done.append(index)
    finally:
        if not dry:
            cleanup(op)
    return {"op": op, "done": done, "commands": ctx["commands"], "notes": ctx["notes"], "dry_run": dry,
            "created": ctx["created"]}


def seat_busy():
    """Есть ли на экране (seat0) сеанс пользователя или экран входа. None - logind недоступен."""
    ids = session_ids()
    if ids is None:
        return None
    for sid in ids:
        result = loginctl("show-session", sid, "--property=Seat", "--property=Class", "--property=State")
        values = dict(line.split("=", 1) for line in (result.stdout or "").splitlines() if "=" in line)
        if values.get("Seat") and values.get("Class") in ("user", "greeter") and values.get("State") != "closing":
            return True
    return False


def restore_display(notes):
    """Вернуть экран входа, если на экране не осталось ни сеанса, ни входа.

    После завершения сеансов (отключение раздела с завершением программ) диспетчер входа с автовходом
    не показывает ни экран входа, ни новый сеанс: экран остаётся пустым. Когда раздел подключён обратно,
    перезапуск диспетчера возвращает экран входа (или сеанс автовхода).
    """
    if not which("systemctl") or unit_state("display-manager.service") != "active" or seat_busy() is not False:
        return
    result = run_soft(["systemctl", "restart", "display-manager.service"], 60)
    if result.returncode == 0:
        notes.append("Экран входа перезапущен: на экране не было ни сеанса, ни входа")
    else:
        notes.append("Экран входа не перезапущен: %s" % ((result.stderr or result.stdout or "").strip() or "ошибка"))


def part_mount(params):
    """Подключить раздел: swap - swapon, иначе по строке fstab или в заданную точку.

    Пустой экран (сеансы завершены отключением этого раздела) возвращается перезапуском диспетчера входа.
    """
    reply = mount_partition(params)
    reply["notes"] = []
    if reply["point"] != "[SWAP]":
        restore_display(reply["notes"])
    return reply


def mount_partition(params):
    """Подключить раздел: swap - swapon, иначе по строке fstab или в заданную точку."""
    device = str(params.get("device") or "")
    if not node_majmin(device):
        raise OpError("Нет устройства %s" % device)
    info = blkid(device)
    if info.get("fstype") == "swap":
        run(["swapon", device], timeout=120)
        return {"device": device, "point": "[SWAP]"}
    point = str(params.get("point") or "")
    if not point:
        part = {"uuid": info.get("uuid") or "", "partuuid": info.get("partuuid") or "", "label": info.get("label") or "",
                "partlabel": "", "path": device}
        point = fstab_mount(parse_fstab(system_fstab_text()), part)
        if not point:
            raise OpError("Для %s нет строки в /etc/fstab: укажите точку подключения" % device)
        run(["mount", point], timeout=300)
        return {"device": device, "point": point}
    if not point.startswith("/") or "\n" in point:
        raise OpError("Точка подключения - абсолютный путь")
    os.makedirs(point, 0o755, exist_ok=True)
    run(["mount", device, point], timeout=300)
    return {"device": device, "point": point}


def part_unmount(params):
    """Отключить раздел (все точки) или выключить swap; force - сначала завершить всё, что его держит."""
    device = str(params.get("device") or "")
    majmin = node_majmin(device)
    if not majmin:
        raise OpError("Нет устройства %s" % device)
    swaps = parse_swaps(read_text("/proc/swaps"))
    if device in swaps or os.path.realpath(device) in swaps:
        run(["swapoff", device], timeout=600)
        return {"device": device, "points": ["[SWAP]"], "notes": []}
    targets = sorted(set(m["target"] for m in mounts_of(parse_mountinfo(read_text("/proc/self/mountinfo")),
                                                      device, majmin)), key=lambda t: (-t.count("/"), t))
    if not targets:
        return {"device": device, "points": [], "notes": []}
    for target in targets:
        if mount_blocked(target, LIVE_BLOCKED):
            raise OpError("%s смонтирован в %s: эту точку нельзя отключить на работающей системе" % (device, target))
    notes = []
    if is_true(params.get("force")):
        left = release_mounts(targets, notes)
        if left:
            raise OpError("Раздел %s занят, программы не завершились: %s" % (device, ", ".join(left)))
    for target in targets:
        result = run(["umount", target], timeout=120, check=False)
        if result.returncode != 0:
            users = mount_users(target)
            text = (result.stderr or result.stdout or "").strip().splitlines()
            raise OpError("Не удалось отключить %s: %s%s" % (target, text[-1] if text else "ошибка umount",
                                                            (". Его держат: " + ", ".join(users)) if users else ""))
    settle()
    return {"device": device, "points": targets, "notes": notes}


# --- Записи загрузки EFI ----------------------------------------------------------------------
#
# efi-inspect читает записи Boot#### и BootOrder прямо из efivarfs (разбор EFI_LOAD_OPTION не зависит
# от версии efibootmgr), разделы EFI и файлы на них (несмонтированный раздел подключается только для
# чтения на время чтения). efi-apply выполняет шаги, собранные ядром: изменения NVRAM идут через
# efibootmgr; запись создаётся без места в BootOrder (-C), порядок задаёт последний шаг.

EFI_GLOBAL = "8be4df61-93ca-11d2-aa0d-00e098032b8c"
EFIVARS = "/sys/firmware/efi/efivars"
EFI_MOUNT_DIR = RUN_DIR + "/efi"
EFI_FILES_MAX = 4000
EFI_BOOT_RE = re.compile(r"^Boot([0-9A-Fa-f]{4})-" + EFI_GLOBAL + "$")
EFI_NUM_RE = re.compile(r"^[0-9A-F]{4}$")
EFI_FILE_RE = re.compile(r"^\\[^\x00-\x1f\"]{1,500}$")
EFI_ARGS_RE = re.compile(r"^[\x20-\x7e]{0,1000}$")
EFI_BBS = {1: "дисковод", 2: "жёсткий диск", 3: "CD/DVD", 4: "PCMCIA", 5: "USB", 6: "сеть", 0x80: "BEV"}
EFI_MESSAGING = {1: "ATAPI", 2: "SCSI", 5: "USB", 11: "MAC", 12: "IPv4", 13: "IPv6", 18: "SATA", 23: "NVMe",
                 24: "URI", 31: "DNS"}


def efi_guid(raw):
    a, b, c = struct.unpack_from("<IHH", raw, 0)
    return "%08x-%04x-%04x-%s-%s" % (a, b, c, raw[8:10].hex(), raw[10:16].hex())


def efi_utf16(data):
    """Строка UCS-2 до нулевого символа и число прочитанных байтов (с нулём)."""
    end = 0
    while end + 1 < len(data) and data[end:end + 2] != b"\0\0":
        end += 2
    return data[:end].decode("utf-16-le", "replace"), min(len(data), end + 2)


def efi_device_path(data):
    """Узлы пути устройства: раздел диска (hd), файл (file), BBS, сообщения (USB, сеть, ...)."""
    nodes = []
    pos = 0
    while pos + 4 <= len(data):
        kind, sub = data[pos], data[pos + 1]
        length = struct.unpack_from("<H", data, pos + 2)[0]
        if length < 4 or pos + length > len(data):
            break
        body = data[pos + 4:pos + length]
        pos += length
        if kind == 0x7F:
            if sub == 0xFF:
                break
            continue
        node = {"type": kind, "subtype": sub, "kind": "other"}
        if kind == 4 and sub == 1 and len(body) >= 38:
            number, start, size = struct.unpack_from("<IQQ", body, 0)
            signature, table, sig_type = body[20:36], body[36], body[37]
            if sig_type == 2:
                text = efi_guid(signature)
            elif sig_type == 1:
                text = "%08x" % struct.unpack_from("<I", signature, 0)[0]
            else:
                text = ""
            node.update(kind="hd", number=number, start=start, size=size, signature=text,
                        table="gpt" if table == 2 else "dos" if table == 1 else "")
        elif kind == 4 and sub == 4:
            node.update(kind="file", path=efi_utf16(body)[0])
        elif kind == 4 and sub in (6, 7):
            node.update(kind="firmware")
        elif kind == 5 and sub == 1:
            text = body[4:].split(b"\0", 1)[0].decode("ascii", "replace") if len(body) > 4 else ""
            device = struct.unpack_from("<H", body, 0)[0] if len(body) >= 2 else 0
            node.update(kind="bbs", text=text or EFI_BBS.get(device, "%d" % device))
        elif kind == 3:
            node.update(kind="messaging", text=EFI_MESSAGING.get(sub, ""))
        nodes.append(node)
    return nodes


def efi_path_text(nodes):
    parts = []
    for node in nodes:
        kind = node["kind"]
        if kind == "hd":
            parts.append("HD(%d,%s,%s)" % (node["number"], node["table"].upper() or "?", node["signature"]))
        elif kind == "file":
            parts.append(node["path"])
        elif kind == "bbs":
            parts.append("BBS(%s)" % node["text"])
        elif kind == "firmware":
            parts.append("Встроенное ПО")
        elif kind == "messaging" and node["text"]:
            parts.append(node["text"])
    return "/".join(parts) if parts else "Устройство"


def efi_args(data):
    """Необязательные данные записи: текст ASCII в UCS-2 (параметры загрузчика) или двоичные данные."""
    if not data:
        return "", False
    if len(data) % 2 == 0:
        text = data.decode("utf-16-le", "replace").rstrip("\0")
        if EFI_ARGS_RE.match(text):
            return text, False
    return data[:64].hex(), True


def efi_load_option(data):
    """EFI_LOAD_OPTION: атрибуты, описание, путь устройства, необязательные данные."""
    if len(data) < 6:
        raise ValueError("короткая запись")
    attrs, path_len = struct.unpack_from("<IH", data, 0)
    label, used = efi_utf16(data[6:])
    start = 6 + used
    nodes = efi_device_path(data[start:start + path_len])
    args, binary = efi_args(data[start + path_len:])
    hd = next((n for n in nodes if n["kind"] == "hd"), None)
    file_path = next((n["path"] for n in nodes if n["kind"] == "file"), "")
    return {"label": label, "attributes": attrs, "active": bool(attrs & 1), "hidden": bool(attrs & 8),
            "hd": hd, "file": file_path, "args": args, "args_binary": binary, "path_text": efi_path_text(nodes),
            "kind": "file" if hd and file_path else "hd" if hd else "other"}


def efi_var(name, root=EFIVARS):
    try:
        with open(posixpath.join(root, "%s-%s" % (name, EFI_GLOBAL)), "rb") as handle:
            data = handle.read()
    except OSError:
        return None
    return data[4:] if len(data) >= 4 else None


def efi_u16(data):
    return struct.unpack_from("<H", data, 0)[0] if data and len(data) >= 2 else None


def efi_boot_nums(root=EFIVARS):
    try:
        names = os.listdir(root)
    except OSError:
        return []
    return sorted(m.group(1).upper() for m in (EFI_BOOT_RE.match(n) for n in names) if m)


def efi_order(root=EFIVARS):
    data = efi_var("BootOrder", root) or b""
    return ["%04X" % v for v in struct.unpack("<%dH" % (len(data) // 2), data[:len(data) // 2 * 2])]


def part_number(path):
    name = posixpath.basename(os.path.realpath(path))
    return as_int(read_text("/sys/class/block/%s/partition" % name).strip())


def esp_files(top):
    """Файлы раздела EFI: пути от корня с обратной косой, размеры; не больше EFI_FILES_MAX."""
    files = []
    truncated = False
    for root, dirs, names in os.walk(top):
        dirs.sort()
        for name in sorted(names):
            full = posixpath.join(root, name)
            if not os.path.isfile(full):
                continue
            if len(files) >= EFI_FILES_MAX:
                truncated = True
                break
            rel = posixpath.relpath(full, top)
            try:
                size = os.path.getsize(full)
            except OSError:
                size = 0
            files.append({"path": "\\" + rel.replace("/", "\\"), "size": size})
        if truncated:
            break
    return files, truncated


def esp_read(device, mounts):
    """Файлы раздела: из точки подключения, иначе - временное подключение только для чтения."""
    majmin = node_majmin(device)
    points = [m["target"] for m in mounts_of(mounts, device, majmin)] if majmin else []
    if points:
        files, truncated = esp_files(sorted(points, key=len)[0])
        return files, truncated, ""
    target = posixpath.join(EFI_MOUNT_DIR, posixpath.basename(device))
    os.makedirs(target, 0o700, exist_ok=True)
    result = run(["mount", "-o", "ro", device, target], timeout=60, check=False)
    if result.returncode != 0:
        try:
            os.rmdir(target)
        except OSError:
            pass
        text = (result.stderr or result.stdout or "").strip().splitlines()
        return [], False, "Раздел не подключается: %s" % (text[-1] if text else "ошибка mount")
    try:
        files, truncated = esp_files(target)
    finally:
        if run(["umount", target], timeout=60, check=False).returncode != 0:
            run(["umount", "-l", target], timeout=60, check=False)
        try:
            os.rmdir(target)
        except OSError:
            pass
    return files, truncated, ""


def efi_inspect():
    data = {"supported": False, "reason": "", "writable": False, "write_reason": "", "arch": os.uname()[4],
            "hostname": read_text("/etc/hostname").strip() or os.uname()[1], "current": "", "next": "",
            "timeout": None, "order": [], "entries": [], "esps": []}
    if not os.path.isdir("/sys/firmware/efi"):
        data["reason"] = "Хост загружен без UEFI (режим BIOS): записей загрузки EFI нет"
        return data
    if not efi_boot_nums() and efi_var("BootOrder") is None:
        if not os.path.ismount(EFIVARS) and which("mount"):
            run(["mount", "-t", "efivarfs", "efivarfs", EFIVARS], timeout=30, check=False)
        if not os.path.isdir(EFIVARS) or not os.listdir(EFIVARS):
            data["reason"] = "Переменные EFI недоступны (efivarfs не подключён)"
            return data
    data["supported"] = True
    if which("efibootmgr"):
        data["writable"] = True
    else:
        data["write_reason"] = "На хосте нет efibootmgr: записи только для просмотра"
    data["order"] = efi_order()
    current, following, timeout = efi_u16(efi_var("BootCurrent")), efi_u16(efi_var("BootNext")), efi_u16(efi_var("Timeout"))
    data["current"] = "%04X" % current if current is not None else ""
    data["next"] = "%04X" % following if following is not None else ""
    data["timeout"] = timeout
    nodes = lsblk_nodes()
    by_partuuid = {n["partuuid"]: n for n in nodes if n["type"] == "part" and n["partuuid"]}
    used = set()
    for num in efi_boot_nums():
        raw = efi_var("Boot" + num)
        if raw is None:
            continue
        try:
            entry = efi_load_option(raw)
        except (ValueError, struct.error):
            entry = {"label": "", "attributes": 0, "active": False, "hidden": False, "hd": None, "file": "",
                     "args": "", "args_binary": False, "path_text": "Повреждённая запись", "kind": "other"}
        entry.update(num=num, in_order=num in data["order"], device="", disk="", stale=False)
        hd = entry["hd"]
        if hd:
            key = hd["signature"] if hd["table"] == "gpt" else "%s-%02x" % (hd["signature"], hd["number"])
            node = by_partuuid.get(key.lower())
            if node:
                entry["device"], entry["disk"] = node["path"], node["parent"]
                used.add(node["path"])
            else:
                entry["stale"] = True
        data["entries"].append(entry)
    mounts = parse_mountinfo(read_text("/proc/self/mountinfo"))
    for node in nodes:
        if node["type"] != "part":
            continue
        esp = node["parttype"] in (ESP_GUID, "0xef", "ef")
        if not esp and not (node["path"] in used and node["fstype"] == "vfat"):
            continue
        item = {"device": node["path"], "disk": node["parent"], "number": part_number(node["path"]),
                "partuuid": node["partuuid"], "uuid": node["uuid"], "label": node["label"], "fstype": node["fstype"],
                "size": node["size"], "esp": esp, "mountpoints": node["mountpoints"], "files": [], "truncated": False,
                "error": ""}
        if node["fstype"] != "vfat":
            item["error"] = "На разделе нет ФС FAT" if not node["fstype"] else "ФС раздела - %s, а не FAT" % node["fstype"]
        else:
            item["files"], item["truncated"], item["error"] = esp_read(node["path"], mounts)
        data["esps"].append(item)
    return data


def efi_bootmgr(args):
    command = ["efibootmgr", "-q"] + args
    result = run(command, timeout=120, check=False)
    if result.returncode != 0:
        text = (result.stderr or result.stdout or "").strip().splitlines()
        raise OpError("efibootmgr: %s" % (text[-1] if text else "код %d" % result.returncode))
    return command


def efi_ref(ref, keys):
    ref = str(ref or "")
    if ref in keys:
        return keys[ref]
    if EFI_NUM_RE.match(ref):
        return ref
    raise OpError("Неизвестная запись: %s" % ref)


def efi_step(step, ctx):
    kind = step.get("do")
    keys = ctx["keys"]
    if kind == "create":
        device = str(step.get("device") or "")
        node = next((n for n in ctx["nodes"] if n["path"] == device and n["type"] == "part"), None)
        if node is None:
            raise OpError("Нет раздела %s" % device)
        if step.get("partuuid") and node["partuuid"] != str(step["partuuid"]).lower():
            raise OpError("Раздел %s изменился после анализа: обновите записи" % device)
        number = part_number(device)
        if not number or not node["parent"]:
            raise OpError("Не удалось определить диск и номер раздела %s" % device)
        label = re.sub(r"[\x00-\x1f]", "", str(step.get("label") or ""))[:100]
        path = str(step.get("file") or "")
        args = str(step.get("args") or "")
        if not label:
            raise OpError("Пустое название записи")
        if not EFI_FILE_RE.match(path) or "\\..\\" in path + "\\":
            raise OpError("Неверный путь файла: %s" % path)
        if not EFI_ARGS_RE.match(args):
            raise OpError("Параметры загрузчика - только символы ASCII")
        before = set(efi_boot_nums())
        command = ["-C", "-d", node["parent"], "-p", str(number), "-L", label, "-l", path]
        if args:
            command += ["-u", "--", args]
        ctx["commands"].append(" ".join(efi_bootmgr(command)))
        created = sorted(set(efi_boot_nums()) - before)
        if len(created) != 1:
            raise OpError("efibootmgr не создал запись «%s»" % label)
        keys[str(step.get("ref") or "")] = created[0]
        ctx["created"].append(created[0])
    elif kind == "delete":
        num = efi_ref(step.get("ref"), keys)
        if num not in efi_boot_nums():
            raise OpError("Записи Boot%s уже нет" % num)
        ctx["commands"].append(" ".join(efi_bootmgr(["-b", num, "-B"])))
    elif kind == "active":
        num = efi_ref(step.get("ref"), keys)
        active = bool(step.get("active"))
        ctx["commands"].append(" ".join(efi_bootmgr(["-b", num, "-a" if active else "-A"])))
        raw = efi_var("Boot" + num)
        if raw is None or bool(struct.unpack_from("<I", raw, 0)[0] & 1) != active:
            raise OpError("Прошивка не изменила запись Boot%s" % num)
    elif kind == "order":
        nums = [efi_ref(ref, keys) for ref in step.get("order") or []]
        ctx["commands"].append(" ".join(efi_bootmgr(["-o", ",".join(nums)] if nums else ["-O"])))
        if efi_order() != nums:
            raise OpError("Прошивка не приняла порядок загрузки")
    elif kind == "next":
        ref = step.get("ref") or ""
        ctx["commands"].append(" ".join(efi_bootmgr(["-n", efi_ref(ref, keys)] if ref else ["-N"])))
    elif kind == "timeout":
        seconds = as_int(step.get("seconds"), -1)
        if not 0 <= seconds <= 65535:
            raise OpError("Неверная задержка: %s" % step.get("seconds"))
        ctx["commands"].append(" ".join(efi_bootmgr(["-t", str(seconds)])))
    else:
        raise OpError("Неизвестный шаг: %s" % kind)


def efi_apply(params):
    """Шаги изменения записей загрузки; ответ - выполненные шаги, номера созданных записей, команды."""
    op = check_op(params.get("op"))
    if not os.path.isdir("/sys/firmware/efi"):
        raise OpError("Хост загружен без UEFI")
    if not which("efibootmgr"):
        raise OpError("На хосте нет efibootmgr")
    ctx = {"op": op, "keys": {}, "created": [], "commands": [], "nodes": lsblk_nodes()}
    done = []
    for step in params.get("steps") or []:
        index = as_int(step.get("index"))
        step_mark(index, "running", step.get("text") or "")
        try:
            efi_step(step, ctx)
        except OpError as error:
            step_mark(index, "failed", str(error))
            raise
        except Exception as error:  # noqa: BLE001 - причина уходит окну одной строкой
            step_mark(index, "failed", "%s: %s" % (type(error).__name__, error))
            raise
        step_mark(index, "done")
        done.append(index)
    return {"op": op, "done": done, "keys": ctx["keys"], "created": ctx["created"], "commands": ctx["commands"]}


# --- Агент обслуживания -----------------------------------------------------------------------
# Хост перезапускается в среду из памяти: своё ядро и initramfs с сетью, sshd, python3 и программами
# работы с дисками. Корень системы там не монтируется, поэтому свободны все разделы. Образ собирает
# dracut самого хоста (драйверы те же, что у работающей системы), вход - kexec (диски и загрузчик
# не меняются) или одноразовый пункт GRUB. Любая перезагрузка агента возвращает обычную систему.

AGENT_DIR = "/run/dno-tool/agent"
AGENT_CONFIG = "/etc/dno-agent/agent.json"
AGENT_MARK = "/run/dno-agent.json"
AGENT_SYSROOT = "/run/dno-agent/sysroot"
AGENT_HELPER = "/usr/lib/dno-agent/agent.py"
AGENT_KEYS = "/etc/dno-agent/authorized_keys"
AGENT_MODULE = "99dno-agent"
AGENT_UNIT = "dno-agent.target"
# Без SSH-сеанса и без операции агент ждёт столько, затем перезагружается в систему; сеанс не дольше AGENT_MAX.
AGENT_IDLE = 30 * 60
AGENT_MAX = 6 * 3600
AGENT_GRUB_ID = "dno-agent-"
AGENT_REQUIRED = ("dracut", "sshd", "ip")
AGENT_SPACE = 256 * MIB
# Программы образа: нет на хосте - не попадут в образ, скрипт сообщит о них как обычно (tools).
AGENT_TOOLS = (
    "sh", "bash", "sshd", "ip", "lsblk", "blkid", "findmnt", "mount", "umount", "sfdisk", "sgdisk", "parted",
    "partx", "resizepart", "wipefs", "blockdev", "udevadm", "dd", "sync", "sleep", "cat", "ls", "cp", "mv", "rm",
    "mkdir", "rmdir", "ln", "chmod", "chown", "stat", "df", "du", "sed", "grep", "awk", "tail", "head", "sort",
    "tr", "cut", "tee", "touch", "readlink", "basename", "dirname", "date", "uname", "env", "kill", "pkill", "ps",
    "setsid", "flock", "timeout", "nohup", "tar", "zstd", "gzip", "pigz", "xz", "mkfs", "mkfs.ext2", "mkfs.ext3",
    "mkfs.ext4", "mkfs.xfs", "mkfs.btrfs", "mkfs.vfat", "mkfs.fat", "mkfs.ntfs", "mkntfs", "mkfs.exfat", "mkswap",
    "swapon", "swapoff", "swaplabel", "e2fsck", "fsck", "fsck.ext4", "fsck.vfat", "fsck.fat", "fsck.exfat",
    "resize2fs", "tune2fs", "e2label", "dumpe2fs", "xfs_growfs", "xfs_admin", "xfs_repair", "xfs_db", "btrfs",
    "btrfstune", "ntfsresize", "ntfslabel", "ntfsfix", "exfatlabel", "fatlabel", "efibootmgr", "grub2-editenv",
    "grub-editenv", "systemctl", "systemd-run", "journalctl", "loginctl", "ssh", "ss", "rsync",
)
# Части sshd новых версий OpenSSH (9.8+: sshd-session, 10.0+: sshd-auth).
AGENT_SSHD_PARTS = ("/usr/libexec/openssh/sshd-session", "/usr/lib/openssh/sshd-session", "/usr/libexec/sshd-session",
                    "/usr/libexec/openssh/sshd-auth", "/usr/lib/openssh/sshd-auth", "/usr/libexec/sshd-auth")
AGENT_NSS = ("/lib64/libnss_files.so.2", "/usr/lib64/libnss_files.so.2", "/lib/x86_64-linux-gnu/libnss_files.so.2",
             "/usr/lib/x86_64-linux-gnu/libnss_files.so.2")
AGENT_PY_SKIP = ("site-packages", "dist-packages", "test", "tests", "idlelib", "tkinter", "turtledemo", "ensurepip",
                 "lib2to3", "pydoc_data", "__pycache__")
# Модули dracut, которые агенту не нужны или мешают: заставка, пробуждение, разблокировка LUKS,
# сборка LVM и RAID, сетевые корни (сеть агент поднимает сам), монтирование корня.
AGENT_OMIT = ("plymouth resume crypt lvm mdraid dmraid multipath network network-legacy network-manager "
              "network-wicked ifcfg nfs iscsi fcoe fcoe-uefi nbd cifs dmsquash-live dmsquash-live-ntfs livenet "
              "rescue usrmount fstab-sys ostree shutdown")
AGENT_DRIVERS = "ext4 xfs btrfs vfat ntfs3 exfat nls_utf8 nls_cp437 nls_iso8859_1 loop"
AGENT_CMDLINE = ("rd.systemd.unit=%s dno.agent=%s rd.luks=0 rd.lvm=0 rd.md=0 rd.dm=0 plymouth.enable=0 "
                 "rd.plymouth=0 panic=30 console=tty0 loglevel=3 systemd.show_status=0 rd.udev.log_level=3")
AGENT_CRASH_GUID = "cfc8fc79-be2e-4ddc-97f0-9f98bfe298a0"
AGENT_EFIVARS = "/sys/firmware/efi/efivars"
KEY_RE = re.compile(r"^ssh-ed25519 [A-Za-z0-9+/=]{20,200}$")
ADDRESS_RE = re.compile(r"^[0-9A-Fa-f.:]{2,45}$")

AGENT_MODULE_SETUP = r'''#!/bin/bash
# dno-tool: агент обслуживания дисков (временный модуль dracut, собирается только по запросу).
check() {
    return 255
}

depends() {
    echo systemd
    return 0
}

installkernel() {
    hostonly='' instmods @DRIVERS@
}

install() {
    inst_multiple -o $(cat "$moddir/tools.list")
    inst_multiple $(cat "$moddir/python.list")
    inst_simple "$moddir/agent.py" /usr/lib/dno-agent/agent.py
    inst_simple "$moddir/agent.json" /etc/dno-agent/agent.json
    inst_simple "$moddir/authorized_keys" /etc/dno-agent/authorized_keys
    inst_simple "$moddir/sshd_config" /etc/ssh/sshd_config
    inst_simple "$moddir/nsswitch.conf" /etc/nsswitch.conf
    while read -r key; do
        [ -n "$key" ] && inst_simple "$key" "$key"
    done < "$moddir/hostkeys.list"
    for unit in dno-agent.target dno-agent-boot.service dno-agent-net.service dno-agent-sshd.service \
            dno-agent-watch.service; do
        inst_simple "$moddir/$unit" "$systemdsystemunitdir/$unit"
    done
    grep '^sshd:' /etc/passwd >> "$initdir/etc/passwd"
    grep '^sshd:' /etc/group >> "$initdir/etc/group"
    mkdir -p "$initdir/root" "$initdir/var/empty/sshd" "$initdir/run/sshd"
    chmod 600 "$initdir/etc/dno-agent/authorized_keys"
}
'''

AGENT_UNITS = {
    "dno-agent.target": """[Unit]
Description=dno-tool: disk maintenance agent
Requires=basic.target
After=basic.target
Wants=dno-agent-boot.service dno-agent-net.service dno-agent-sshd.service dno-agent-watch.service
AllowIsolate=yes
""",
    "dno-agent-boot.service": """[Unit]
Description=dno-tool: agent start
After=systemd-udev-trigger.service systemd-udevd.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=@PYTHON@ -I /usr/lib/dno-agent/agent.py boot
""",
    "dno-agent-net.service": """[Unit]
Description=dno-tool: agent network
After=dno-agent-boot.service

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=@PYTHON@ -I /usr/lib/dno-agent/agent.py net
""",
    "dno-agent-sshd.service": """[Unit]
Description=dno-tool: agent sshd
After=dno-agent-net.service

[Service]
ExecStartPre=@PYTHON@ -I /usr/lib/dno-agent/agent.py sshd-dirs
ExecStart=@SSHD@ -D -e -f /etc/ssh/sshd_config
Restart=always
RestartSec=2
""",
    "dno-agent-watch.service": """[Unit]
Description=dno-tool: agent watchdog
After=dno-agent-boot.service

[Service]
ExecStart=@PYTHON@ -I /usr/lib/dno-agent/agent.py watch
Restart=always
RestartSec=5
""",
}

# Помощник внутри образа: подготовка, сеть, каталоги sshd и сторож возврата в систему.
AGENT_HELPER_SOURCE = r'''"""dno-tool: агент обслуживания дисков (среда в памяти)."""
import json
import os
import subprocess
import sys
import time

CONFIG = "/etc/dno-agent/agent.json"
MARK = "/run/dno-agent.json"
LEASE = "/run/dno-tool/clone/lease.json"
VCONSOLE = ("/usr/lib/systemd/systemd-vconsole-setup", "/lib/systemd/systemd-vconsole-setup")
SSHD_DIRS = ("/var/empty/sshd", "/var/empty", "/run/sshd", "/usr/share/empty.sshd", "/var/lib/empty")


def load():
    with open(CONFIG, encoding="utf-8") as handle:
        return json.load(handle)


def read(path):
    try:
        with open(path, encoding="utf-8") as handle:
            return handle.read()
    except OSError:
        return ""


def run(command, timeout=60):
    try:
        return subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, timeout=timeout).returncode
    except (OSError, subprocess.SubprocessError):
        return -1


def console(cfg, status):
    net = cfg.get("net") or {}
    lines = ["", "  dno-tool: режим обслуживания дисков", "",
             "  Компьютер %s работает из памяти, диски не подключены." % (cfg.get("hostname") or ""),
             "  Адрес: %s, порт SSH %s" % (net.get("address") or "?", cfg.get("port")),
             "  Не выключайте компьютер: с ним работает dno-tool.", "", "  " + status, ""]
    try:
        with open("/dev/tty1", "w", encoding="utf-8") as handle:
            handle.write("\033[2J\033[H" + "\n".join(lines) + "\n")
    except OSError:
        pass


def clear_grub(cfg):
    """Сбросить одноразовый пункт GRUB (страховка: обычно его сбрасывает сам GRUB)."""
    env = cfg.get("grubenv")
    if not env:
        return
    point = "/run/dno-agent/grubenv"
    os.makedirs(point, exist_ok=True)
    options = "rw"
    if env.get("subvol") not in (None, "", "/"):
        options += ",subvol=" + env["subvol"]
    if run(["mount", "-o", options, "/dev/disk/by-uuid/" + env["uuid"], point], 120) != 0:
        return
    try:
        for tool in ("grub2-editenv", "grub-editenv"):
            if run([tool, point + "/" + env["path"].lstrip("/"), "unset", "next_entry"]) == 0:
                break
    finally:
        run(["umount", point], 120)


def boot(cfg):
    for path in VCONSOLE:
        if os.path.exists(path):
            run([path])
            break
    console(cfg, "Запуск...")
    run(["udevadm", "settle", "-t", "30"], 60)
    clear_grub(cfg)
    os.makedirs("/run/dno-tool", exist_ok=True)
    data = {"op": cfg.get("op"), "method": cfg.get("method"), "since": int(time.time()),
            "boot_id": read("/proc/sys/kernel/random/boot_id").strip()}
    with open(MARK + ".tmp", "w", encoding="utf-8") as handle:
        json.dump(data, handle)
    os.replace(MARK + ".tmp", MARK)
    return 0


def find_dev(mac):
    for name in sorted(os.listdir("/sys/class/net")):
        if read("/sys/class/net/%s/address" % name).strip().lower() == mac.lower():
            return name
    return ""


def net(cfg):
    conf = cfg.get("net") or {}
    dev = ""
    for _ in range(90):
        dev = find_dev(conf.get("mac") or "")
        if dev:
            break
        time.sleep(1)
    if not dev:
        console(cfg, "Нет сетевой карты %s" % conf.get("mac"))
        return 1
    run(["ip", "link", "set", dev, "up"])
    for _ in range(30):
        if read("/sys/class/net/%s/carrier" % dev).strip() == "1":
            break
        time.sleep(1)
    run(["ip", "addr", "add", "%s/%s" % (conf["address"], conf["prefix"]), "dev", dev])
    if conf.get("gateway"):
        run(["ip", "route", "add", "default", "via", conf["gateway"], "dev", dev])
    console(cfg, "Сеть готова, ожидание dno-tool")
    return 0


def sshd_dirs():
    for path in SSHD_DIRS:
        os.makedirs(path, 0o755, exist_ok=True)
        os.chmod(path, 0o755)
    return 0


def connections(port):
    count = 0
    for path in ("/proc/net/tcp", "/proc/net/tcp6"):
        for line in read(path).splitlines()[1:]:
            bits = line.split()
            if len(bits) > 3 and bits[3] == "01" and int(bits[1].rsplit(":", 1)[1], 16) == port:
                count += 1
    return count


def lease_active():
    try:
        data = json.loads(read(LEASE) or "{}")
    except ValueError:
        return False
    return bool(data) and data.get("expires", 0) > time.time()


def reboot(cfg):
    console(cfg, "Возврат в систему...")
    os.sync()
    run(["systemctl", "reboot"], 30)
    time.sleep(90)
    try:
        with open("/proc/sysrq-trigger", "w") as handle:
            handle.write("b")
    except OSError:
        pass


def watch(cfg):
    idle = int(cfg.get("idle") or 1800)
    limit = int(cfg.get("max") or 21600)
    port = int(cfg.get("port") or 22)
    start = last = time.monotonic()
    while True:
        now = time.monotonic()
        busy = lease_active()
        active = busy or connections(port) > 0
        if active:
            last = now
        if (not active and now - last >= idle) or (now - start >= limit and not busy):
            reboot(cfg)
            return 0
        if busy:
            status = "Идёт операция с дисками"
        elif active:
            status = "dno-tool подключён"
        else:
            status = "Нет связи с dno-tool: возврат в систему через %d мин" % max(1, int((idle - now + last) // 60))
        console(cfg, status)
        time.sleep(15)


def main(argv):
    command = argv[0] if argv else ""
    if command == "sshd-dirs":
        return sshd_dirs()
    cfg = load()
    if command == "boot":
        return boot(cfg)
    if command == "net":
        return net(cfg)
    if command == "watch":
        return watch(cfg)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
'''


def agent_config():
    """Настройки агента, если скрипт работает в нём, иначе None."""
    if not os.path.exists(AGENT_MARK):
        return None
    return read_json(AGENT_CONFIG) or None


class SystemFstab:
    """Путь к /etc/fstab системы. В агенте корень системы подключается на время чтения или правки,
    пустой путь - корень недоступен (раздел удалён, ФС не читается); причина - в error."""

    def __init__(self, write=False, root=None):
        self.write = write
        self.mounted = False
        self.error = ""
        # Корень системы вместо записанного в настройках агента (корень только что восстановлен).
        self.root = root

    def __enter__(self):
        cfg = agent_config()
        if cfg is None:
            return "/etc/fstab"
        root = self.root if self.root is not None else (cfg.get("root") or {})
        if not root.get("uuid"):
            self.error = "в описании агента нет UUID корня системы"
            return ""
        os.makedirs(AGENT_SYSROOT, 0o755, exist_ok=True)
        if os.path.ismount(AGENT_SYSROOT):
            # Осталось от прерванной команды: иначе ФС корня занята прежним подключением.
            run(["umount", "-l", AGENT_SYSROOT], timeout=120, check=False)
        options = ["rw" if self.write else "ro"]
        if root.get("fstype") == "btrfs" and root.get("subvol") not in (None, "", "/"):
            options.append("subvol=" + root["subvol"])
        device = resolve_spec("UUID=" + root["uuid"]) or ""
        errors = []
        for source in [s for s in (device, "UUID=" + root["uuid"]) if s]:
            command = ["mount", "-o", ",".join(options), source, AGENT_SYSROOT]
            if root.get("fstype"):
                command[1:1] = ["-t", root["fstype"]]
            result = run(command, timeout=120, check=False)
            if result.returncode == 0:
                self.mounted = True
                return AGENT_SYSROOT + "/etc/fstab"
            text = " ".join((result.stderr or result.stdout or "").strip().splitlines()[-2:])
            if text and text not in errors:
                errors.append(text)
        # Сообщения ядра - только пояснение: без dmesg причина отказа mount не должна теряться.
        try:
            kernel = run(["dmesg"], timeout=30, check=False).stdout or ""
        except OpError:
            kernel = ""
        lines = [l.strip() for l in kernel.splitlines() if re.search(r"EXT4|XFS|BTRFS|VFS|mount", l, re.I)]
        self.error = "UUID=%s (%s%s): %s%s" % (
            root["uuid"], root.get("fstype") or "?", ", устройство " + device if device else ", устройства нет",
            "; ".join(errors) or "mount без сообщения", "; ядро: " + " | ".join(lines[-3:]) if lines else "")
        return ""

    def __exit__(self, *exc):
        if self.mounted:
            run(["umount", AGENT_SYSROOT], timeout=120, check=False)


def system_fstab_text():
    """Текст /etc/fstab системы; пусто, если его не прочитать: разметка видна и без него."""
    try:
        with SystemFstab() as path:
            return read_text(path) if path else ""
    except OpError:
        return ""


def ip_json(args) -> list:
    result = run(["ip", "-j"] + list(args), timeout=30, check=False)
    try:
        data = json.loads(result.stdout or "[]")
    except ValueError:
        return []
    return data if isinstance(data, list) else []


def agent_peer():
    """Адрес ядра, каким его видит хост (SSH_CONNECTION сеанса), иначе пусто."""
    bits = os.environ.get("SSH_CONNECTION", "").split()
    return bits[0] if bits and ADDRESS_RE.match(bits[0]) else ""


def net_kind(dev, who="агент"):
    """Пусто - обычная сетевая карта, иначе причина, по которой агент (who) её не поднимет."""
    base = "/sys/class/net/" + dev
    if os.path.isdir(base + "/wireless") or os.path.exists(base + "/phy80211"):
        return "Связь с хостом идёт по Wi-Fi: %s поднимает только проводную сеть" % who
    if os.path.isdir(base + "/bonding"):
        return "Связь с хостом идёт через объединение карт (bond): %s его не поднимает" % who
    if os.path.isdir(base + "/bridge"):
        return "Связь с хостом идёт через мост (%s): %s его не поднимает" % (dev, who)
    if not os.path.exists(base + "/device"):
        return "Связь с хостом идёт через виртуальный интерфейс %s (VLAN, туннель): %s его не поднимает" % (dev, who)
    return ""


def agent_network(peer="", who="агент"):
    """Сеть агента (или установщика: who) - та же карта и тот же адрес, по которым ядро видит хост сейчас."""
    route = (ip_json(["route", "get", peer]) if peer and ADDRESS_RE.match(peer) else []) or \
        ip_json(["route", "show", "default"])
    if not route:
        return {"ok": False, "reason": "Не найден маршрут к ядру"}
    dev = str(route[0].get("dev") or "")
    if not dev or not re.match(r"^[0-9A-Za-z._@:-]{1,32}$", dev):
        return {"ok": False, "reason": "Не найдена сетевая карта маршрута к ядру"}
    reason = net_kind(dev, who)
    if reason:
        return {"ok": False, "reason": reason, "dev": dev}
    source = str(route[0].get("prefsrc") or "")
    address, prefix = "", 0
    for link in ip_json(["addr", "show", "dev", dev]):
        for item in link.get("addr_info") or []:
            if item.get("family") != "inet":
                continue
            if not address or item.get("local") == source:
                address, prefix = str(item.get("local") or ""), as_int(item.get("prefixlen"))
    if not address:
        return {"ok": False, "reason": "У %s нет адреса IPv4: %s работает только с IPv4" % (dev, who), "dev": dev}
    gateway = str(route[0].get("gateway") or "")
    if not gateway:
        default = ip_json(["route", "show", "default", "dev", dev])
        gateway = str(default[0].get("gateway") or "") if default else ""
    mac = read_text("/sys/class/net/%s/address" % dev).strip().lower()
    # NetworkManager может подменять MAC карты (cloned-mac-address, случайный MAC): после перезагрузки в
    # агент или установщик у карты снова заводской MAC, и карта ищется по нему (ip link: permaddr).
    link = ip_json(["link", "show", "dev", dev])
    permanent = str((link[0].get("permaddr") if link else "") or "").strip().lower()
    cloned = ""
    if re.match(r"^[0-9a-f]{2}(:[0-9a-f]{2}){5}$", permanent) and permanent != mac:
        cloned, mac = mac, permanent
    if not re.match(r"^[0-9a-f]{2}(:[0-9a-f]{2}){5}$", mac):
        return {"ok": False, "reason": "Не прочитан MAC-адрес %s" % dev, "dev": dev}
    return {"ok": True, "reason": "", "dev": dev, "mac": mac, "cloned_mac": cloned, "address": address,
            "prefix": prefix, "gateway": gateway}


def agent_kernel():
    kver = os.uname()[2]
    for path in ("/boot/vmlinuz-" + kver, "/lib/modules/%s/vmlinuz" % kver, "/boot/vmlinux-" + kver):
        if os.path.isfile(path):
            break
    else:
        return {"kver": kver, "vmlinuz": "", "reason": "Нет образа работающего ядра %s в /boot" % kver}
    if not os.path.isdir("/lib/modules/" + kver):
        return {"kver": kver, "vmlinuz": path, "reason": "Нет модулей работающего ядра %s" % kver}
    return {"kver": kver, "vmlinuz": path, "reason": ""}


def grub_dir():
    for path in ("/boot/grub2", "/boot/grub"):
        if os.path.isfile(path + "/grub.cfg"):
            return path
    return ""


def grub_tool(name):
    return which("grub2-" + name) or which("grub-" + name)


def grub_entry(text, kernel_name):
    """Подготовка (insmod, search, set root...) и команды пункта меню, который грузит это ядро:
    (строки подготовки, команда linux, путь ядра для GRUB, команда initrd) или None."""
    block, depth = None, 0
    for line in text.splitlines():
        stripped = line.strip()
        if block is None:
            if stripped.startswith("menuentry ") and stripped.endswith("{"):
                block, depth = [], 1
            continue
        depth += stripped.count("{") - stripped.count("}")
        if depth <= 0:
            words = [item.split() for item in block]
            linux = [w for w in words if w and w[0] in ("linux", "linuxefi", "linux16")]
            if linux and len(linux[0]) > 1 and linux[0][1].rsplit("/", 1)[-1] == kernel_name:
                initrd = next((w[0] for w in words if w and w[0].startswith("initrd")), "initrd")
                # savedefault пункта сделал бы агент пунктом по умолчанию (GRUB_DEFAULT=saved) навсегда.
                prep = [item.rstrip() for item, w in zip(block, words) if w and w[0] not in (
                    "linux", "linuxefi", "linux16", "initrd", "initrdefi", "initrd16", "echo", "savedefault")]
                return prep, linux[0][0], linux[0][1], initrd
            block = None
            continue
        block.append(line)
    return None


def mount_info(path):
    """(тип ФС, устройство) файловой системы, где лежит path."""
    result = run(["findmnt", "-no", "FSTYPE,SOURCE", "-T", path], timeout=30, check=False)
    bits = (result.stdout or "").split()
    return tuple((bits + ["", ""])[:2])


def grub_writable(fstype, source):
    """GRUB пишет свой файл окружения (save_env) только на простую ФС раздела: не btrfs, zfs, LVM, RAID."""
    return fstype not in ("btrfs", "zfs") and not source.startswith(("/dev/md", "/dev/mapper/", "/dev/dm-"))


def esp_env():
    """Файл окружения GRUB на разделе EFI (vfat) для одноразового пункта, когда настройки GRUB лежат там,
    куда GRUB писать не умеет: {path, uuid, grub_path} или None."""
    for point in ("/boot/efi", "/efi"):
        result = run(["findmnt", "-no", "FSTYPE,SOURCE", "--mountpoint", point], timeout=30, check=False)
        bits = (result.stdout or "").split()
        fstype, source = (bits + ["", ""])[:2]
        if fstype != "vfat" or not grub_writable(fstype, source):
            continue
        uuid = blkid(source).get("uuid") or ""
        if re.match(r"^[0-9A-Fa-f-]{4,36}$", uuid):
            return {"path": point + "/" + INSTALL_ESP_ENV, "uuid": uuid, "grub_path": "/" + INSTALL_ESP_ENV}
    return None


def grub_support(kernel, esp=False):
    """Можно ли загрузить пункт GRUB один раз. Обычно это next_entry (grub2-reboot), который GRUB сам
    сбрасывает в grubenv своих настроек. Настройки на btrfs, zfs, LVM или RAID GRUB не перезапишет; тогда
    при esp отметка «один раз» хранится в файле окружения на разделе EFI (env в ответе)."""
    directory = grub_dir()
    if not directory:
        return {"ok": False, "reason": "Нет настроек GRUB (/boot/grub2/grub.cfg)"}
    if not grub_tool("editenv"):
        return {"ok": False, "reason": "Нет grub2-editenv"}
    text = read_text(directory + "/grub.cfg")
    if "custom.cfg" not in text:
        return {"ok": False, "reason": "Настройки GRUB не читают custom.cfg"}
    if not kernel["vmlinuz"].startswith("/boot/") or not grub_entry(text, posixpath.basename(kernel["vmlinuz"])):
        return {"ok": False, "reason": "В меню GRUB нет пункта работающего ядра"}
    fstype, source = mount_info(directory)
    if not grub_writable(fstype, source):
        place = fstype if fstype in ("btrfs", "zfs") else "LVM, RAID или шифрованном томе"
        env = esp_env() if esp else None
        if env is None:
            return {"ok": False, "reason": "GRUB не сбросит одноразовый пункт: его настройки на %s%s" % (
                place, " (раздела EFI с vfat для отметки тоже нет)" if esp else "")}
        return {"ok": True, "reason": "", "dir": directory, "env": env}
    if not grub_tool("reboot") or "next_entry" not in text:
        return {"ok": False, "reason": "Нет grub2-reboot или настройки GRUB не читают next_entry"}
    return {"ok": True, "reason": "", "dir": directory}


def kexec_support():
    if not which("kexec"):
        installer = "dnf" if which("dnf") else "yum" if which("yum") else "apt-get" if which("apt-get") else ""
        return {"ok": False, "reason": "Нет kexec (пакет kexec-tools)", "installable": bool(installer)}
    if read_text("/proc/sys/kernel/kexec_load_disabled").strip() == "1":
        return {"ok": False, "reason": "kexec запрещён ядром (kexec_load_disabled)", "installable": False}
    lockdown = read_text("/sys/kernel/security/lockdown")
    locked = "[integrity]" in lockdown or "[confidentiality]" in lockdown
    return {"ok": True, "reason": "", "installable": False, "locked": locked}


def agent_support(params):
    """Можно ли перевести хост в режим обслуживания и каким способом."""
    if agent_config() is not None:
        return {"ok": False, "reason": "Хост уже в режиме обслуживания", "active": True, "method": ""}
    peer = str(params.get("peer") or "") or agent_peer()
    kernel = agent_kernel()
    kexec = kexec_support()
    grub = grub_support(kernel)
    network = agent_network(peer)
    missing = [name for name in AGENT_REQUIRED if not which(name)]
    # Пункт GRUB - перезагрузка через прошивку, оборудование сбрасывается; kexec - когда пункт GRUB невозможен:
    # ядро агента после kexec на части машин падает или зависает.
    method = "grub" if grub["ok"] else "kexec" if kexec["ok"] else ""
    if missing:
        reason = "На хосте нет " + ", ".join(missing)
    elif kernel["reason"]:
        reason = kernel["reason"]
    elif not network["ok"]:
        reason = network["reason"]
    elif not method and not kexec.get("installable"):
        reason = "%s; %s" % (kexec["reason"], grub["reason"])
    else:
        reason = ""
    try:
        space = shutil.disk_usage(posixpath.dirname(AGENT_DIR) if os.path.isdir(posixpath.dirname(AGENT_DIR))
                                  else "/run").free
    except OSError:
        space = 0
    if not reason and space < AGENT_SPACE:
        reason = "В /run мало места для образа агента: нужно %d МиБ" % (AGENT_SPACE // MIB)
    return {"ok": not reason, "reason": reason, "method": method, "kexec": kexec, "grub": grub,
            "install": "kexec-tools" if not kexec["ok"] and kexec.get("installable") else "",
            "network": network, "kernel": kernel["kver"], "active": False}


def install_kexec():
    phase("Установка kexec-tools")
    if which("dnf") or which("yum"):
        command = [which("dnf") or which("yum"), "-y", "install", "kexec-tools"]
        env = None
    elif which("apt-get"):
        command = ["apt-get", "install", "-y", "kexec-tools"]
        env = dict(os.environ, LC_ALL="C", LANG="C", DEBIAN_FRONTEND="noninteractive")
    else:
        raise OpError("Нет менеджера пакетов для установки kexec-tools")
    result = run(command, timeout=1200, check=False, env=env)
    if result.returncode != 0 or not which("kexec"):
        tail = (result.stderr or result.stdout or "").strip().splitlines()
        raise OpError("kexec-tools не установлен: %s" % (tail[-1] if tail else "код %d" % result.returncode))


def agent_python_files():
    """python3 и его стандартная библиотека без тестов, IDE, tkinter и сторонних пакетов."""
    import sysconfig

    exe = which("python3") or sys.executable
    files = [exe, os.path.realpath(exe)]
    paths = sysconfig.get_paths()
    bases = sorted(set(p for p in (paths.get("stdlib"), paths.get("platstdlib")) if p and os.path.isdir(p)))
    for base in bases:
        for root, dirs, names in os.walk(base):
            dirs[:] = [d for d in dirs if d not in AGENT_PY_SKIP and not d.startswith("config-")]
            for name in names:
                if not name.endswith((".pyc", ".pyo", ".exe", ".a")) and " " not in name:
                    files.append(posixpath.join(root, name))
    return files


def agent_root_info():
    """Корень системы: из него агент читает и правит /etc/fstab."""
    result = run(["findmnt", "-no", "UUID,FSTYPE,FSROOT", "-T", "/etc"], timeout=30, check=False)
    bits = (result.stdout or "").split()
    uuid, fstype, fsroot = (bits + ["", "", ""])[:3]
    return {"uuid": uuid.lower(), "fstype": fstype, "subvol": fsroot if fstype == "btrfs" else ""}


def grubenv_info(directory):
    result = run(["findmnt", "-no", "UUID,FSROOT,TARGET", "-T", directory], timeout=30, check=False)
    bits = (result.stdout or "").split()
    uuid, fsroot, target = (bits + ["", "", ""])[:3]
    if not uuid:
        return None
    inner = posixpath.relpath(posixpath.join(directory, "grubenv"), target)
    return {"uuid": uuid.lower(), "subvol": fsroot if fsroot not in ("", "/") else "", "path": inner}


def agent_files(op, params, network, kernel, grub):
    """Файлы модуля dracut агента: {имя: (содержимое, права)}."""
    python = os.path.realpath(which("python3") or sys.executable)
    sshd = which("sshd")
    port = as_int(params.get("port"), 22)
    keys = sorted(path for path in (posixpath.join("/etc/ssh", n) for n in os.listdir("/etc/ssh"))
                  if re.match(r"^/etc/ssh/ssh_host_[a-z0-9]+_key$", path) and os.path.isfile(path))
    if not keys:
        raise OpError("На хосте нет ключей сервера SSH (/etc/ssh/ssh_host_*_key)")
    # Адрес ядра в from= - только тот, что видел сам хост (через NAT ядро видит себя иначе).
    seen = agent_peer()
    peer = seen or str(params.get("peer") or "")
    options = "restrict,pty" + (',from="%s"' % seen if seen else "")
    sshd_lines = ["Port %d" % port, "ListenAddress 0.0.0.0"] + ["HostKey " + key for key in keys] + [
        "PermitRootLogin prohibit-password", "AuthorizedKeysFile " + AGENT_KEYS, "PubkeyAuthentication yes",
        "PasswordAuthentication no", "ChallengeResponseAuthentication no", "UsePAM no", "StrictModes no",
        "UseDNS no", "PrintMotd no", "PidFile /run/sshd.pid", "Subsystem sftp internal-sftp"]
    tools = []
    for name in AGENT_TOOLS:
        path = which(name)
        if path and path not in tools:
            tools.append(path)
    tools += [path for path in AGENT_SSHD_PARTS + AGENT_NSS if os.path.exists(path)]
    config = {"op": op, "method": params.get("method"), "port": port, "peer": peer, "net": network,
              "hostname": read_text("/etc/hostname").strip() or os.uname()[1], "idle": AGENT_IDLE, "max": AGENT_MAX,
              "root": agent_root_info(), "grubenv": grubenv_info(grub["dir"]) if params.get("method") == "grub"
              else None, "kernel": kernel["kver"]}
    units = {name: (text.replace("@PYTHON@", python).replace("@SSHD@", sshd), 0o644)
             for name, text in AGENT_UNITS.items()}
    files = {
        "module-setup.sh": (AGENT_MODULE_SETUP.replace("@DRIVERS@", AGENT_DRIVERS), 0o755),
        "tools.list": ("\n".join(tools) + "\n", 0o644),
        "python.list": ("\n".join(agent_python_files()) + "\n", 0o644),
        "hostkeys.list": ("\n".join(keys + [k + ".pub" for k in keys if os.path.isfile(k + ".pub")]) + "\n", 0o644),
        "agent.py": (AGENT_HELPER_SOURCE, 0o644),
        "agent.json": (json.dumps(config, ensure_ascii=False, indent=1), 0o600),
        "authorized_keys": ("%s %s dno-agent:%s\n" % (options, params["pubkey"], op), 0o600),
        "sshd_config": ("\n".join(sshd_lines) + "\n", 0o600),
        "nsswitch.conf": ("passwd: files\ngroup: files\nshadow: files\nhosts: files\n", 0o644),
    }
    files.update(units)
    return files


def agent_cmdline(op):
    return AGENT_CMDLINE % (AGENT_UNIT, op)


def agent_dracut_base(directory):
    """Каталог dracut со ссылками на системный и временным модулем агента: /usr/lib/dracut не меняется."""
    source = "/usr/lib/dracut"
    if not os.path.isdir(source + "/modules.d"):
        raise OpError("Не найден каталог модулей dracut (%s/modules.d)" % source)
    base = posixpath.join(directory, "dracut")
    os.makedirs(base + "/modules.d", 0o755)
    for name in os.listdir(source):
        if name != "modules.d":
            os.symlink(posixpath.join(source, name), posixpath.join(base, name))
    for name in os.listdir(source + "/modules.d"):
        if name != AGENT_MODULE:
            os.symlink(posixpath.join(source, "modules.d", name), posixpath.join(base, "modules.d", name))
    module = posixpath.join(base, "modules.d", AGENT_MODULE)
    os.makedirs(module, 0o755)
    return base, module


def grub_block(op, prep, linux, kernel_path, initrd, image_name):
    lines = ["### BEGIN dno-agent %s" % op,
             "menuentry 'dno-tool: режим обслуживания' --unrestricted --id %s%s {" % (AGENT_GRUB_ID, op)]
    lines += ["\t" + line.strip() for line in prep]
    lines += ["\t%s %s %s" % (linux, kernel_path, agent_cmdline(op)),
              "\t%s %s/%s" % (initrd, posixpath.dirname(kernel_path), image_name), "}", "### END dno-agent %s" % op]
    return "\n".join(lines) + "\n"


def drop_grub_block(text, op, tag="dno-agent"):
    """custom.cfg без блока операции (op="" - без всех блоков вида tag: агента или установщика)."""
    out, skip = [], False
    for line in text.splitlines(True):
        stripped = line.strip()
        if stripped.startswith("### BEGIN %s " % tag) and (not op or stripped.endswith(" " + op)):
            skip = True
            continue
        if skip:
            if stripped.startswith("### END %s " % tag):
                skip = False
            continue
        out.append(line)
    return "".join(out)


def agent_prepare(params):
    """Образ агента и подготовка входа; ответ - номер загрузки до входа, способ и команды."""
    op = check_op(params.get("op"))
    if not KEY_RE.match(str(params.get("pubkey") or "")):
        raise OpError("Неверный ключ ядра")
    method = str(params.get("method") or "")
    if method not in ("kexec", "grub"):
        raise OpError("Неизвестный способ входа: %s" % method)
    params = dict(params, peer=agent_peer() or str(params.get("peer") or ""))
    if params["peer"] and not ADDRESS_RE.match(params["peer"]):
        raise OpError("Неверный адрес ядра")
    if lease_holder():
        raise OpError("Хост занят операцией клонирования")
    if snapshots_busy():
        raise OpError("На хосте идёт операция «Снимков ФС»")
    if method == "kexec" and is_true(params.get("install_kexec")) and not which("kexec"):
        install_kexec()
    support = agent_support(params)
    if not support["ok"]:
        raise OpError(support["reason"])
    if not support[method]["ok"]:
        raise OpError(support[method]["reason"])
    network, kernel = support["network"], agent_kernel()
    directory = posixpath.join(AGENT_DIR, op)
    commands = []
    try:
        if os.path.isdir(directory):
            shutil.rmtree(directory)
        os.makedirs(directory, 0o700)
        base, module = agent_dracut_base(directory)
        grub = support["grub"]
        for name, (text, mode) in agent_files(op, params, network, kernel, grub).items():
            path = posixpath.join(module, name)
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(text)
            os.chmod(path, mode)
        checked = run([which("sshd"), "-t", "-f", posixpath.join(module, "sshd_config")], timeout=60, check=False)
        if checked.returncode != 0:
            tail = (checked.stderr or checked.stdout or "").strip().splitlines()
            raise OpError("Настройки sshd агента: %s" % (tail[-1] if tail else "код %d" % checked.returncode))
        image = posixpath.join(directory, "agent.img")
        command = ["dracut", "--force", "--hostonly", "--no-hostonly-cmdline", "--no-early-microcode",
                   "--kver", kernel["kver"], "--add", "dno-agent kernel-network-modules i18n", "--omit", AGENT_OMIT,
                   image]
        commands.append(" ".join(command))
        phase("Сборка образа агента (dracut, несколько минут)")
        env = dict(os.environ, LC_ALL="C", LANG="C", dracutbasedir=base)
        result = run(command, timeout=1800, check=False, env=env)
        if result.returncode != 0 or not os.path.isfile(image):
            tail = [l for l in (result.stderr or result.stdout or "").strip().splitlines() if l.strip()]
            raise OpError("dracut: %s" % (tail[-1] if tail else "код %d" % result.returncode))
        os.chmod(image, 0o600)
        size = os.path.getsize(image)
        cmdline = agent_cmdline(op)
        if method == "kexec":
            phase("Загрузка ядра агента (kexec)")
            args = ["--initrd=" + image, "--command-line=" + cmdline, kernel["vmlinuz"]]
            errors = []
            for variant in (["kexec", "-s", "-l"], ["kexec", "-l"]):
                result = run(variant + args, timeout=180, check=False)
                commands.append(" ".join(variant + args))
                if result.returncode == 0:
                    break
                tail = (result.stderr or result.stdout or "").strip().splitlines()
                errors.append(tail[-1] if tail else "код %d" % result.returncode)
            else:
                raise OpError("kexec не загрузил ядро агента: %s" % "; ".join(errors))
            if read_text("/sys/kernel/kexec_loaded").strip() != "1":
                raise OpError("kexec не загрузил ядро агента")
        else:
            boot_dir = "/boot"
            name = "dno-agent-%s.img" % op
            if shutil.disk_usage(boot_dir).free < size + 32 * MIB:
                raise OpError("В %s мало места для образа агента: нужно %d МиБ" % (boot_dir, size // MIB + 32))
            shutil.copyfile(image, posixpath.join(boot_dir, name))
            os.chmod(posixpath.join(boot_dir, name), 0o600)
            text = read_text(posixpath.join(grub["dir"], "grub.cfg"))
            prep, linux, kernel_path, initrd = grub_entry(text, posixpath.basename(kernel["vmlinuz"]))
            custom = posixpath.join(grub["dir"], "custom.cfg")
            original = drop_grub_block(read_text(custom), op)
            with open(custom, "w", encoding="utf-8") as handle:
                handle.write(original + ("" if not original or original.endswith("\n") else "\n")
                             + grub_block(op, prep, linux, kernel_path, initrd, name))
            entry = AGENT_GRUB_ID + op
            run([grub_tool("reboot"), entry], timeout=60)
            commands.append("%s %s" % (grub_tool("reboot"), entry))
            env_text = run([grub_tool("editenv"), "list"], timeout=60, check=False).stdout or ""
            if "next_entry=" + entry not in env_text:
                raise OpError("GRUB не принял одноразовый пункт агента")
        write_json(posixpath.join(directory, "state.json"), {"op": op, "method": method, "size": size})
    except Exception:
        agent_cleanup({"op": op})
        raise
    return {"op": op, "method": method, "boot_id": boot_id(), "commands": commands, "size": size,
            "network": network, "kernel": kernel["kver"]}


def agent_enter(params):
    """Вход в агент через 3 с (ответ успевает уйти ядру): systemctl kexec или перезагрузка в пункт GRUB."""
    op = check_op(params.get("op"))
    state = read_json(posixpath.join(AGENT_DIR, op, "state.json"))
    if not state:
        raise OpError("Образ агента не подготовлен")
    if state.get("method") == "kexec":
        if read_text("/sys/kernel/kexec_loaded").strip() != "1":
            raise OpError("Ядро агента не загружено (kexec)")
        run(["systemd-run", "--quiet", "--on-active=3", "--unit", "dno-agent-enter-%d" % int(time.time()),
             which("systemctl") or "systemctl", "kexec"], timeout=60)
        return {"op": op, "method": "kexec", "scheduled": True}
    reboot_host()
    return {"op": op, "method": "grub", "scheduled": True}


def agent_leave():
    """Из агента - перезагрузка в систему (одноразовый вход уже использован)."""
    if agent_config() is None:
        raise OpError("Хост не в режиме обслуживания")
    return reboot_host()


def agent_status():
    mark = (read_json(AGENT_MARK) or None) if os.path.exists(AGENT_MARK) else None
    # identity: по железу ядро узнаёт хост и после замены системы (образ, переустановка: другой machine-id).
    return {"agent": mark, "boot_id": boot_id(), "machine_id": read_text("/etc/machine-id").strip(),
            "identity": host_identity()}


def agent_crash():
    """Журнал сбоя ядра агента из переменных EFI (efi-pstore): хвост последнего сбоя, переменные удаляются."""
    import zlib

    folder = AGENT_EFIVARS
    if not os.path.isdir(folder):
        return ""
    parts = []
    for name in os.listdir(folder):
        if not name.startswith("dump-type0-") or not name.endswith("-" + AGENT_CRASH_GUID):
            continue
        path = posixpath.join(folder, name)
        bits = name[:-len(AGENT_CRASH_GUID) - 1].split("-")
        try:
            with open(path, "rb") as handle:
                data = handle.read()[4:]
        except OSError:
            continue
        if bits and bits[-1] == "C":
            for wbits in (-15, 15):
                try:
                    data = zlib.decompress(data, wbits)
                    break
                except zlib.error:
                    pass
        parts.append((as_int(bits[3]) if len(bits) > 3 else 0, as_int(bits[2]) if len(bits) > 2 else 0,
                      data.decode("utf-8", "replace")))
        if which("chattr"):
            run(["chattr", "-i", path], timeout=30, check=False)
        try:
            os.unlink(path)
        except OSError:
            pass
    if not parts:
        return ""
    # Последний сбой: наибольший номер записи, часть 1 - конец журнала.
    count = max(p[0] for p in parts)
    text = "".join(p[2] for p in sorted((p for p in parts if p[0] == count), key=lambda p: -p[1]))
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    marks = [i for i, line in enumerate(lines) if re.search(r"Kernel panic|BUG:|Oops|RIP:|Call Trace", line)]
    start = max(0, (marks[0] if marks else len(lines)) - 5)
    return " | ".join(lines[start:start + 25])[:3000]


def agent_cleanup(params):
    """Убрать всё, что подготовка входа оставила в системе: загруженное ядро kexec, образ в /boot,
    пункт custom.cfg и next_entry GRUB, каталог операции."""
    op = check_op(params.get("op"))
    removed = []
    if agent_config() is not None:
        raise OpError("Хост в режиме обслуживания: уборка - после возврата в систему")
    if which("kexec") and read_text("/sys/kernel/kexec_loaded").strip() == "1":
        run(["kexec", "-u"], timeout=60, check=False)
    path = "/boot/dno-agent-%s.img" % op
    if os.path.exists(path):
        os.unlink(path)
        removed.append(path)
    directory = grub_dir()
    if directory:
        custom = posixpath.join(directory, "custom.cfg")
        text = read_text(custom)
        if "dno-agent %s" % op in text:
            left = drop_grub_block(text, op)
            if left.strip():
                with open(custom, "w", encoding="utf-8") as handle:
                    handle.write(left)
            else:
                os.unlink(custom)
            removed.append(custom)
        tool = grub_tool("editenv")
        listed = run([tool, "list"], timeout=60, check=False).stdout if tool else ""
        if tool and "next_entry=%s%s" % (AGENT_GRUB_ID, op) in (listed or ""):
            run([tool, "-", "unset", "next_entry"], timeout=60, check=False)
            removed.append("next_entry")
    crash = agent_crash()
    path = posixpath.join(AGENT_DIR, op)
    if os.path.isdir(path):
        shutil.rmtree(path, ignore_errors=True)
    return {"op": op, "removed": removed, "crash": crash}


# --- Установка системы с образа ISO ------------------------------------------------------------
# Образ ISO целиком пишется в раздел хоста (install-write), ядро и initrd установщика копируются с него
# в /boot, одноразовый пункт GRUB грузит их с корнем установщика на этом разделе (root=live:UUID=...).
# Дальше установку ведёт человек через экран установщика (TLS на INSTALL_SCREEN_PORT, только для ядра),
# хост выходит в сеть тем же адресом.

INSTALL_TAG = "dno-install"
INSTALL_GRUB_ID = "dno-install-"


def install_name(op):
    """Имя пункта GRUB и каталога в /boot: номер запуска уже начинается с «install-»."""
    return INSTALL_GRUB_ID + (op[len("install-"):] if op.startswith("install-") else op)
INSTALL_BOOT = "/boot"
INSTALL_MOUNT = RUN_DIR + "/install"
INSTALL_ARG_RE = re.compile(r"^[A-Za-z0-9._:=,/@+ -]{1,4000}$")
INSTALL_PATH_RE = re.compile(r"^(/[A-Za-z0-9_.+-]{1,64}){1,6}$")
INSTALL_UUID_MARK = "@ISO_UUID@"
INSTALL_SPARE = 32 * MIB
INSTALL_REQUIRED = ("wipefs", "blkid", "mount", "umount")
# Образ в память (rd.live.ram): dracut копирует squashfs живого образа в /run, а systemd initrd монтирует
# /run с пределом 20% памяти. Образ больше предела обрезается молча (dd без вывода ошибок), загрузка встаёт
# на чёрном экране. Дополнительный initrd (cpio после initrd образа) кладёт хук cmdline, который до
# копирования поднимает предел /run.
# Отметка одноразового пункта на разделе EFI (настройки GRUB на btrfs и т. п.): файл окружения GRUB.
INSTALL_ESP_ENV = "EFI/dno/grubenv"
INSTALL_ESP_VAR = "dno_install"
INSTALL_RAM_INITRD = "dno-install.img"
INSTALL_RAM_HOOK = "lib/dracut/hooks/cmdline/10-dno-live-ram.sh"
# Установщик (anaconda) защищает раздел, смонтированный в /run/initramfs/live, вместе с его диском и не
# предлагает этот диск для установки. Образ уже в памяти: хук pre-pivot отключает раздел образа (после
# сверки размера копии), диск становится доступен целиком (полная переустановка).
INSTALL_RAM_RELEASE_HOOK = "lib/dracut/hooks/pre-pivot/99-dno-live-ram.sh"
INSTALL_RAM_RELEASE_SCRIPT = """# dno-tool: the live image is in RAM, release its partition so the installer offers the whole disk
if getargbool 0 rd.live.ram && [ -f /run/initramfs/squashed.img ] \\
        && grep -q " /run/initramfs/live " /proc/mounts; then
    dno_src=$(stat -c %s /run/initramfs/live/LiveOS/squashfs.img 2>/dev/null)
    dno_ram=$(stat -c %s /run/initramfs/squashed.img 2>/dev/null)
    if [ -n "$dno_src" ] && [ "$dno_src" = "$dno_ram" ]; then
        if umount /run/initramfs/live || umount -l /run/initramfs/live; then
            echo "dno-tool: live image partition released, its disk is available for installation" > /dev/kmsg
        fi
    else
        echo "dno-tool: live image copy in RAM is incomplete ($dno_ram of $dno_src bytes)" > /dev/kmsg
    fi
    unset dno_src dno_ram
fi
"""
# Журнал установщика на /boot хоста: установщик живёт в памяти, и после возврата в систему его журнал
# пропадает. Хук pre-pivot (параметр dno.log=<UUID ФС>:<каталог>) ставит в корень установщика службу,
# которая сохраняет состояние сети, сообщения ядра и журнал в INSTALL_LOG_DIR на ФС /boot хоста; она
# пишет каждые 15 с первые INSTALL_LOG_PASSES проходов (пока установщик ещё не трогает диски) и ещё раз при
# остановке (выключение, перезагрузка: последние записи журнала показывают причину), и не трогает раздел,
# если его уже подключил установщик (или его уже нет). Каталог не начинается с
# INSTALL_GRUB_ID: уборка пункта установщика его не удаляет, его читает install-support.
INSTALL_LOG_DIR = "dno-installer-log"
INSTALL_LOG_ARG = "dno.log"
INSTALL_LOG_HOOK = "lib/dracut/hooks/pre-pivot/98-dno-install-log.sh"
INSTALL_LOG_RUN = "lib/dracut/hooks/pre-pivot/dno-install-log.run"
INSTALL_LOG_UNIT = "lib/dracut/hooks/pre-pivot/dno-install-log.unit"
INSTALL_LOG_HOOK_SCRIPT = """# dno-tool: installer log to the host's /boot (dno.log=<fs uuid>:<directory>)
dno_log=$(getarg dno.log=)
if [ -n "$dno_log" ] && [ -d /sysroot/etc/systemd/system ]; then
    { echo "uptime $(cat /proc/uptime)"; echo "== initrd network"; ip -br link; ip addr; ip route; } > /run/dno-install-initrd.txt 2>&1
    echo "$dno_log" > /run/dno-install-log.target
    cp /lib/dracut/hooks/pre-pivot/dno-install-log.run /sysroot/etc/dno-install-log.sh
    chmod 755 /sysroot/etc/dno-install-log.sh
    cp /lib/dracut/hooks/pre-pivot/dno-install-log.unit /sysroot/etc/systemd/system/dno-install-log.service
    for dno_t in anaconda.target multi-user.target; do
        mkdir -p /sysroot/etc/systemd/system/$dno_t.wants
        ln -sf ../dno-install-log.service /sysroot/etc/systemd/system/$dno_t.wants/dno-install-log.service
    done
    echo "dno-tool: installer log goes to $dno_log" > /dev/kmsg
fi
unset dno_log dno_t
"""
INSTALL_LOG_UNIT_TEXT = """[Unit]
Description=dno-tool: installer log to the host's /boot
DefaultDependencies=no
After=local-fs.target

[Service]
Type=simple
ExecStart=/etc/dno-install-log.sh
ExecStop=/etc/dno-install-log.sh final
TimeoutStopSec=30
"""
INSTALL_LOG_PASSES = 12
# Одни команды для мастера ISO и сетевой загрузки Recovery. Проверку связи
# выбирает вызывающая сторона: шлюз в мастере, HTTPS-источник в Recovery.
# Карта установщика - по MAC из BOOTIF= (имя у неё обычное, как в установленной системе).
INSTALL_NETWORK_FIX = """install_dev() {
    mac=$(tr ' ' '\\n' < /proc/cmdline | sed -n 's/^BOOTIF=01-//p' | head -n 1 | tr 'A-F-' 'a-f:')
    [ -n "$mac" ] || return 1
    for f in /sys/class/net/*; do
        [ "$(cat "$f/address" 2>/dev/null)" = "$mac" ] && { echo "${f##*/}"; return 0; }
    done
    return 1
}
install_network_fix() {
    dev=$(install_dev) || return 1
    case "$1" in
        dev) echo "$dev" ;;
        offload) ethtool -K "$dev" rx off tx off sg off tso off gso off gro off ;;
        restart) ip link set "$dev" down; sleep 2; ip link set "$dev" up ;;
        *) return 2 ;;
    esac
}
"""
# Экран установщика без пароля VNC (оба способа установки: раздел хоста и DNO Recovery). Xvnc слушает
# только локальный сокет, dno-screen.py принимает ядро dno-tool на порту VNC хоста (тот же порт, что у kmsvnc
# системы и консоли Recovery: окно программы просто переподключается) по TLS 1.3 с проверкой обоих
# сертификатов; имя экрана INSTALL_SCREEN_DESKTOP отличает установщик от kmsvnc. Файлы - в корне initramfs:
# dno-agent.pem (ключ и сертификат экрана), dno-core.der (сертификат ядра), dno-screen-port (порт);
# INSTALL_SCREEN_SETUP в хуке pre-pivot ставит службы в /run/systemd/system.
INSTALL_SCREEN_PORT = 5900
INSTALL_SCREEN_DESKTOP = "DNO Install"
INSTALL_SCREEN_HOOKS = ("lib/dracut/hooks/pre-pivot/80-dno-screen.sh", "var/lib/dracut/hooks/pre-pivot/80-dno-screen.sh")
INSTALL_SCREEN_HOOK_SCRIPT = """# dno-tool: installer screen over TLS
if [ -x /dno-screen-setup ] && ! [ -e /run/dno-screen/setup.done ]; then
    if /dno-screen-setup; then
        : > /run/dno-screen/setup.done
        echo "dno-tool: installer screen on TCP $(cat /run/dno-screen/dno-screen-port 2>/dev/null || echo 5900) (TLS)" > /dev/kmsg
    else
        echo "dno-tool: installer screen setup failed" > /dev/kmsg
    fi
fi
"""
INSTALL_SCREEN_SETUP = """#!/bin/sh
# dno-tool: installer screen over TLS. Xvnc listens on a local socket only, dno-screen.py accepts the
# dno-tool core on the host VNC port (TLS 1.3, both certificates checked), no VNC password.
set -eu
dir=/run/dno-screen
units=/run/systemd/system
umask 077
mkdir -p "$dir"
for f in dno-agent.pem dno-core.der dno-screen.py dno-screen-port dno-url dno.crt dno-fix.sh; do
    if [ -e "/$f" ]; then cp "/$f" "$dir/"; fi
done
umask 022
mkdir -p "$units/anaconda.service.d"
# No PrivateNetwork: Anaconda %post scripts run in a chroot of the new system and reach X only through the
# abstract socket @/tmp/.X11-unix/X1, which belongs to the network namespace. TCP stays closed by -nolisten tcp
# and -rfbport -1, RFB goes through the 0600 Unix socket.
cat >"$units/dno-xvnc.service" <<'EOF'
[Unit]
Description=dno-tool installer Xvnc
[Service]
ExecStart=/usr/bin/Xvnc :1 -nolisten tcp -localhost yes -rfbport -1 -rfbunixpath /run/dno-screen/rfb -rfbunixmode 0600 -SecurityTypes None -desktop "DNO Install" -geometry 1280x800 -AcceptSetDesktopSize=1 -depth 24 -AlwaysShared -noreset
ExecStartPost=/bin/sh -c 'until test -S /tmp/.X11-unix/X1 && test -S /run/dno-screen/rfb; do sleep 0.2; done'
TimeoutStartSec=30
EOF
# With DISPLAY set Anaconda does not start a window manager; Openbox maximizes the installer
# and follows Xvnc size changes.
cat >"$units/dno-openbox.service" <<'EOF'
[Unit]
Description=dno-tool installer window manager
Requires=dno-xvnc.service
After=dno-xvnc.service
[Service]
Environment=DISPLAY=:1 HOME=/root LC_ALL=C
ExecStart=/usr/bin/openbox --sm-disable
ExecStartPost=/bin/sh -c 'until /usr/bin/xprop -root _NET_SUPPORTING_WM_CHECK | grep -q "window id"; do sleep 0.1; done'
TimeoutStartSec=10
Restart=on-failure
RestartSec=2
EOF
cat >"$units/dno-screen.service" <<'EOF'
[Unit]
Description=dno-tool installer screen (TLS)
Requires=dno-xvnc.service
After=dno-xvnc.service
[Service]
ExecStart=/usr/bin/python3 -I /run/dno-screen/dno-screen.py
Restart=on-failure
RestartSec=3
EOF
cat >"$units/anaconda.service.d/dno-screen.conf" <<'EOF'
[Unit]
Requires=dno-xvnc.service
Wants=dno-screen.service dno-openbox.service
After=dno-xvnc.service dno-openbox.service
[Service]
Environment=DISPLAY=:1
EOF
"""
INSTALL_SCREEN_SOURCE = r'''"""Экран установщика: TLS на порту VNC хоста к локальному сокету Xvnc. Выполняется в установщике
(Python 3.8 и новее)."""

import asyncio
import ssl
import subprocess
import time
import urllib.request
from pathlib import Path

ROOT = Path("/run/dno-screen")


async def copy(reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
    """Передать поток до отключения одной из сторон."""
    while data := await reader.read(65536):
        writer.write(data)
        await writer.drain()


async def relay(reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
    """Только после проверки сертификата ядра открыть локальный сокет Xvnc."""
    try:
        local, display = await asyncio.open_unix_connection(str(ROOT / "rfb"))
        tasks = [asyncio.create_task(copy(reader, display)), asyncio.create_task(copy(local, writer))]
        try:
            await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        finally:
            for task in tasks:
                task.cancel()
            display.close()
            await asyncio.gather(*tasks, return_exceptions=True)
    finally:
        writer.close()


def screen_context() -> ssl.SSLContext:
    """Доверять только сертификату ядра dno-tool."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.verify_mode = ssl.CERT_REQUIRED
    context.load_verify_locations(cadata=(ROOT / "dno-core.der").read_bytes())
    context.load_cert_chain(str(ROOT / "dno-agent.pem"))
    return context


def report(stage: str) -> bool:
    """Проверить связь с тем же HTTPS-источником, который отдал LiveOS."""
    try:
        url = (ROOT / "dno-url").read_text("ascii")
        context = ssl.create_default_context(cafile=str(ROOT / "dno.crt"))
        with urllib.request.urlopen(url + "stage/" + stage, context=context, timeout=3) as response:
            return response.status == 204
    except (OSError, ValueError):
        return False


def install_card() -> bool:
    """Карта установщика задана MAC в BOOTIF= (по нему её находит dno-fix.sh)."""
    try:
        return "BOOTIF=" in Path("/proc/cmdline").read_text()
    except OSError:
        return False


def prepare_network() -> None:
    """После запуска Anaconda интерфейс может потерять связь, сохранив адрес и carrier. Проверка идёт через
    HTTPS-источник Recovery; у установщика с раздела хоста его нет, связь там проверяет журнал установщика."""
    if not (ROOT / "dno-url").is_file():
        return
    marker = ROOT / "network-checked"
    if marker.exists():
        return
    marker.touch()
    report("desktop")
    # Не открывать экран на коротком промежутке между dracut и сменой профиля сети.
    time.sleep(12)
    if report("network") or not install_card():
        return
    fix = ["/bin/sh", str(ROOT / "dno-fix.sh")]
    subprocess.run([*fix, "offload"], check=False)
    time.sleep(2)
    if report("network"):
        return
    print("LiveOS: no response from ISO source, restarting the network card once", flush=True)
    subprocess.run([*fix, "restart"], check=False)
    for _ in range(5):
        time.sleep(2)
        if report("restored"):
            break


def screen_port() -> int:
    """Порт VNC хоста (файл dno-screen-port от ядра), без файла - 5900."""
    try:
        port = int((ROOT / "dno-screen-port").read_text("ascii").strip())
    except (OSError, ValueError):
        return 5900
    return port if 0 < port < 65536 else 5900


async def main() -> None:
    """Принять соединения ядра."""
    server = await asyncio.start_server(relay, "0.0.0.0", screen_port(), ssl=screen_context(), ssl_handshake_timeout=6)
    async with server:
        await asyncio.get_running_loop().run_in_executor(None, report, "listening")
        await server.serve_forever()


if __name__ == "__main__":
    prepare_network()
    asyncio.run(main())
'''
INSTALL_SCREEN_PEM_RE = re.compile(r"^-----BEGIN PRIVATE KEY-----\n[A-Za-z0-9+/=\n]+-----END PRIVATE KEY-----\n"
                                   r"-----BEGIN CERTIFICATE-----\n[A-Za-z0-9+/=\n]+-----END CERTIFICATE-----\n$")


def install_screen_files(screen):
    """Файлы экрана установщика для initramfs: {путь: (содержимое, права)}; screen - {key: PEM ключа и
    сертификата экрана, core: сертификат ядра base64 DER, port: порт VNC хоста} от ядра."""
    if not isinstance(screen, dict):
        raise OpError("Нет ключей экрана установщика: обновите ядро dno-tool")
    pem = str(screen.get("key") or "")
    if len(pem) > 8192 or not INSTALL_SCREEN_PEM_RE.match(pem):
        raise OpError("Неверный ключ экрана установщика")
    try:
        core = base64.b64decode(str(screen.get("core") or ""), validate=True)
    except (ValueError, TypeError):
        raise OpError("Неверный сертификат ядра для экрана установщика")
    if not 0 < len(core) <= 4096:
        raise OpError("Неверный сертификат ядра для экрана установщика")
    port = screen.get("port", INSTALL_SCREEN_PORT)
    if type(port) is not int or not 0 < port < 65536:
        raise OpError("Неверный порт экрана установщика")
    files = {"dno-screen-setup": (INSTALL_SCREEN_SETUP.encode("ascii"), 0o755),
             "dno-screen.py": (INSTALL_SCREEN_SOURCE.encode("utf-8"), 0o644),
             "dno-screen-port": (str(port).encode("ascii"), 0o644),
             "dno-agent.pem": (pem.encode("ascii"), 0o600),
             "dno-core.der": (core, 0o600)}
    for hook in INSTALL_SCREEN_HOOKS:
        files[hook] = (INSTALL_SCREEN_HOOK_SCRIPT.encode("ascii"), 0o644)
    return files


INSTALL_LOG_SCRIPT = """#!/bin/sh
# dno-tool: save the installer network state, kernel messages and journal to the host's /boot
""" + INSTALL_NETWORK_FIX + """
target=$(cat /run/dno-install-log.target 2>/dev/null) || exit 0
uuid=${target%%:*}
dir=${target#*:}
mnt=/run/dno-install-log
out=/run/dno-install-log.txt
hist=/run/dno-install-log.history
fix=0
n=0
[ "$1" = final ] && n=${PASSES}
while :; do
    n=$((n + 1))
    # installer network: if the gateway does not answer, turn off NIC offloads, then restart the link once
    gw=$(ip route 2>/dev/null | awk '/^default/ {print $3; exit}')
    dev=$(install_dev) || dev=none
    ok=no
    [ -n "$gw" ] && ping -c 2 -W 1 -I "$dev" "$gw" >/dev/null 2>&1 && ok=yes
    stats=$(cat /sys/class/net/$dev/statistics/rx_packets /sys/class/net/$dev/statistics/tx_packets 2>/dev/null | tr '\n' ' ')
    echo "$(cut -d' ' -f1 /proc/uptime) pass=$n dev=$dev gateway=$ok rx/tx=$stats neigh=$(ip neigh show dev "$dev" 2>/dev/null | awk '{print $1"="$NF}' | tr '\n' ' ')" >> "$hist"
    if [ "$ok" = no ] && [ "$1" != final ]; then
        if [ $fix -eq 0 ]; then
            install_network_fix offload >> "$hist" 2>&1
            echo "offload off" >> "$hist"
        elif [ $fix -eq 1 ]; then
            install_network_fix restart
            echo "link restarted" >> "$hist"
        fi
        fix=$((fix + 1))
    fi
    {
        echo "== $(date) pass $n $1"
        cat /proc/cmdline
        echo "== links"; ip -br link; ip addr; ip route; ip neigh
        echo "== NetworkManager"; nmcli -f DEVICE,TYPE,STATE,CONNECTION device 2>&1; nmcli -f NAME,UUID,DEVICE,TYPE connection show 2>&1
        for f in /sys/class/net/*; do echo "$f carrier=$(cat $f/carrier 2>/dev/null) operstate=$(cat $f/operstate 2>/dev/null) address=$(cat $f/address 2>/dev/null)"; done
        echo "== listening"; ss -ltn 2>&1
        echo "== counters"; ip -s link 2>&1
        for dev in /sys/class/net/*; do
            d=${dev##*/}; [ "$d" = lo ] && continue
            echo "-- $d"; ethtool -i "$d" 2>&1; ethtool "$d" 2>&1 | grep -iE 'speed|duplex|link detected|auto-neg'
            ethtool -S "$d" 2>&1 | grep -iE 'rx|tx|err|drop|miss' | head -n 30
        done
        echo "== offload $dev"; ethtool -k "$dev" 2>&1 | grep -E 'checksum|segmentation|scatter|receive-offload' | grep -v fixed
        echo "== snmp"; grep -E '^(Ip|Icmp|Udp|Tcp):' /proc/net/snmp 2>&1
        echo "== reach"; [ -n "$gw" ] && ping -c 2 -W 1 -I "$dev" "$gw" 2>&1 | tail -n 3; ip neigh 2>&1
        echo "== history"; cat "$hist" 2>&1
        echo "== arp sysctl"; sysctl net.ipv4.conf.all.arp_ignore net.ipv4.conf.all.arp_filter net.ipv4.conf.all.rp_filter "net.ipv4.conf.$dev.arp_ignore" "net.ipv4.conf.$dev.rp_filter" 2>&1
        echo "== firewall"; for u in firewalld nftables iptables ebtables arptables; do echo "$u: $(systemctl is-active $u 2>&1)"; done
        nft list ruleset 2>&1 | head -n 200; iptables-save 2>&1 | head -n 80; arptables -L 2>&1 | head -n 20
        echo "== nic kernel"; dmesg 2>&1 | grep -iE "r8169|r8168|realtek.*eth|$dev|link (up|down)|eth0" | head -n 60
        echo "== initrd"; cat /run/dno-install-initrd.txt 2>&1
        echo "== kernel"; dmesg 2>&1 | tail -n 500
        echo "== journal"; journalctl -b --no-pager -o short-monotonic 2>&1 | grep -iE 'networkmanager|carrier|link|r816|eth|enp|dhcp|vnc|anaconda|firmware|reboot|shutdown|error|fail' | grep -v 'blivet' | tail -n 2000
        echo "== journal tail"; journalctl -b --no-pager -o short-monotonic -n 300 2>&1
    } > "$out" 2>&1
    dev=$(blkid -U "$uuid" 2>/dev/null)
    if [ -n "$dev" ] && ! grep -q "^$dev " /proc/mounts; then
        opt=rw
        [ "$(blkid -o value -s TYPE "$dev" 2>/dev/null)" = btrfs ] && opt=rw,subvolid=5
        mkdir -p "$mnt"
        if mount -o "$opt" "$dev" "$mnt"; then
            mkdir -p "$mnt$dir" && cp "$out" "$mnt$dir/installer.log"
            sync
            umount "$mnt" || umount -l "$mnt"
        fi
    fi
    [ $n -ge ${PASSES} ] && exit 0
    sleep 15
done
""".replace("${PASSES}", str(INSTALL_LOG_PASSES))
INSTALL_RAM_SCRIPT = """# dno-tool: room in /run for rd.live.ram (systemd limits it to 20% of memory)
if getargbool 0 rd.live.ram; then
    if mount -o remount,size=90% /run; then
        echo "dno-tool: /run enlarged to 90% of memory for the live image" > /dev/kmsg
    else
        echo "dno-tool: /run could not be enlarged, the live image may not fit" > /dev/kmsg
    fi
fi
"""


def newc_archive(files):
    """Архив cpio newc (формат initramfs ядра) из файлов {путь: (содержимое, права)}; каталоги уже есть
    в предыдущем initrd."""
    out = bytearray()

    def add(name, data, mode, ino):
        raw = name.encode("utf-8") + b"\0"
        head = "070701" + "".join("%08X" % value for value in (
            ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(raw), 0))
        out.extend(head.encode("ascii") + raw)
        out.extend(b"\0" * (-len(out) % 4))
        out.extend(data)
        out.extend(b"\0" * (-len(out) % 4))

    for ino, (name, (data, mode)) in enumerate(sorted(files.items()), 1):
        add(name, data, statmod.S_IFREG | mode, ino)
    add("TRAILER!!!", b"", 0, 0)
    out.extend(b"\0" * (-len(out) % 512))
    return bytes(out)


def install_log_target():
    """dno.log для установщика: UUID ФС, где лежит /boot, и путь INSTALL_LOG_DIR от её корня (у btrfs - от
    верхнего тома); пусто - не определить."""
    result = run(["findmnt", "-n", "-o", "UUID,FSROOT,TARGET", "--target", INSTALL_BOOT], timeout=30, check=False)
    parts = (result.stdout or "").split()
    if len(parts) != 3 or not re.match(r"^[0-9A-Fa-f-]{8,64}$", parts[0]):
        return ""
    uuid, fsroot, target = parts
    inside = posixpath.relpath(INSTALL_BOOT, target) if target != INSTALL_BOOT else ""
    path = posixpath.normpath(posixpath.join("/", fsroot.lstrip("/"), "" if inside in ("", ".") else inside,
                                             INSTALL_LOG_DIR))
    if not re.match(r"^(/[A-Za-z0-9_.@+-]{1,64}){1,8}$", path):
        return ""
    return "%s=%s:%s" % (INSTALL_LOG_ARG, uuid.lower(), path)


def install_log():
    """Журнал установщика прошлой загрузки на /boot: {path, time, size} или None."""
    path = posixpath.join(INSTALL_BOOT, INSTALL_LOG_DIR, "installer.log")
    try:
        info = os.stat(path)
    except OSError:
        return None
    return {"path": path, "time": int(info.st_mtime), "size": info.st_size}


INSTALL_IMAGE_CONFIGS = ("EFI/BOOT/grub.cfg", "boot/grub2/grub.cfg", "boot/grub/grub.cfg", "EFI/BOOT/BOOT.conf",
                         "isolinux/isolinux.cfg", "syslinux/syslinux.cfg", "isolinux.cfg")
INSTALL_IMAGE_SKIP = ("Packages", "repodata", "packages", "pool", "dists")
INSTALL_IMAGE_FILES = 5000


def install_image_files(top):
    """Настройки загрузчика и размеры файлов образа (до трёх уровней, без каталогов пакетов)."""
    configs, files = {}, {}
    for name in INSTALL_IMAGE_CONFIGS:
        path = posixpath.join(top, name)
        if os.path.isfile(path) and os.path.getsize(path) <= 1024 * 1024:
            with open(path, "rb") as handle:
                configs[name] = handle.read().decode("utf-8", "replace")
    for root, dirs, names in os.walk(top):
        depth = root[len(top):].count("/")
        dirs[:] = [] if depth >= 3 else [d for d in dirs if d not in INSTALL_IMAGE_SKIP]
        for name in names:
            path = posixpath.join(root, name)
            if os.path.isfile(path) and not os.path.islink(path):
                files["/" + posixpath.relpath(path, top)] = os.path.getsize(path)
            if len(files) >= INSTALL_IMAGE_FILES:
                return configs, files
    return configs, files


def install_images(params):
    """Разделы ISO 9660 на дисках хоста (образы, записанные раньше): {images: [{device, size, label, uuid,
    configs, files, error}]}; ядро само находит в них пункт установки."""
    images = []
    for node in lsblk_nodes():
        if node.get("type") != "part" or (node.get("fstype") or "") != "iso9660":
            continue
        device = node.get("path") or ""
        info = blkid(device)
        item = {"device": device, "size": as_int(node.get("size")), "label": info.get("label") or "",
                "uuid": info.get("uuid") or "", "configs": {}, "files": {}, "error": ""}
        points = node.get("mountpoints") or []
        try:
            if points:
                item["configs"], item["files"] = install_image_files(points[0])
            else:
                with TempMount(device, posixpath.join(INSTALL_MOUNT, "scan-" + posixpath.basename(device)), "ro",
                               "iso9660") as top:
                    item["configs"], item["files"] = install_image_files(top)
        except Exception as error:  # noqa: BLE001 - раздел не читается: причина в ответе
            item["error"] = str(error) or error.__class__.__name__
        images.append(item)
    return {"images": images}


def install_dirs():
    try:
        names = os.listdir(INSTALL_BOOT)
    except OSError:
        return []
    return sorted(posixpath.join(INSTALL_BOOT, n) for n in names if n.startswith(INSTALL_GRUB_ID))


def secure_boot():
    """Включена ли безопасная загрузка UEFI (переменная SecureBoot): True, False или None - неизвестно."""
    try:
        with open(posixpath.join(EFIVARS, "SecureBoot-" + EFI_GLOBAL), "rb") as handle:
            data = handle.read()
    except OSError:
        return None
    return bool(len(data) >= 5 and data[4] == 1)


def install_support(params):
    """Можно ли загрузить установщик с раздела образа: сеть для VNC, одноразовый пункт GRUB, место в /boot."""
    if agent_config() is not None:
        return {"ok": False, "reason": "Хост в режиме обслуживания: установка запускается из системы"}
    peer = str(params.get("peer") or "") or agent_peer()
    network = agent_network(peer, "установщик")
    kernel = agent_kernel()
    grub = grub_support(kernel, esp=True) if not kernel["reason"] else {"ok": False, "reason": kernel["reason"]}
    missing = [name for name in INSTALL_REQUIRED if not which(name)]
    try:
        boot_free = shutil.disk_usage(INSTALL_BOOT).free
    except OSError:
        boot_free = 0
    warnings = []
    secure = secure_boot()
    if secure:
        warnings.append("Включена безопасная загрузка: ядро установщика должно быть подписано ключом, которому "
                        "доверяет загрузчик хоста")
    if grub.get("env"):
        warnings.append("Настройки GRUB на %s: отметку одноразового пункта GRUB хранит на разделе EFI (%s)"
                        % (mount_info(grub["dir"])[0] or "этой ФС", grub["env"]["path"]))
    leftovers = install_dirs()
    if leftovers:
        warnings.append("Остались файлы прежнего запуска установщика: %s (новый запуск их уберёт)" %
                        ", ".join(leftovers))
    reason = ""
    if missing:
        reason = "На хосте нет " + ", ".join(missing)
    elif not network.get("ok"):
        reason = network.get("reason") or "Сеть хоста не определена"
    elif not grub.get("ok"):
        reason = grub.get("reason") or "Одноразовый пункт GRUB недоступен"
    memory = 0
    for line in read_text("/proc/meminfo").splitlines():
        if line.startswith("MemTotal:"):
            memory = as_int(line.split()[1]) * 1024
    return {"ok": not reason, "reason": reason, "memory": memory, "network": network, "grub": {"ok": bool(grub.get("ok")),
            "reason": grub.get("reason") or ""}, "boot_free": boot_free, "uefi": os.path.isdir("/sys/firmware/efi"),
            "secure_boot": secure, "hostname": read_text("/etc/hostname").strip() or os.uname()[1],
            "warnings": warnings, "pending": bool(leftovers), "installer_log": install_log()}


def install_device(device, size=0):
    """Раздел для образа: блочное устройство раздела, не подключён, не подкачка, никем не занят."""
    if not isinstance(device, str) or not re.match(r"^/dev/[0-9A-Za-z/._-]{1,80}$", device):
        raise OpError("Неверный путь раздела")
    try:
        mode = os.stat(device).st_mode
    except OSError:
        raise OpError("Нет устройства %s" % device) from None
    if not statmod.S_ISBLK(mode):
        raise OpError("%s - не блочное устройство" % device)
    name = posixpath.basename(os.path.realpath(device))
    if not os.path.exists("/sys/class/block/%s/partition" % name):
        raise OpError("%s - не раздел" % device)
    point = mount_of_any(device)
    if point:
        raise OpError("Раздел %s подключён (%s)" % (device, point))
    if os.path.realpath(device) in [os.path.realpath(p) for p in parse_swaps(read_text("/proc/swaps"))]:
        raise OpError("Раздел %s - включённая подкачка" % device)
    holders = sys_holders(device)
    if holders:
        raise OpError("Раздел %s занят: %s" % (device, ", ".join(holders)))
    if size and device_size(device) < size:
        raise OpError("Раздел %s меньше образа" % device)
    return device


def install_write(params, stdin_fd=0):
    """Образ из stdin в раздел: подписи прежних ФС стираются, данные пишутся с исключительным открытием
    устройства, в конце fsync и blkid. Поток короче size - ошибка."""
    check_op(params.get("op"))
    size = as_int(params.get("size"))
    if size <= 0:
        raise OpError("Неверный размер образа")
    device = install_device(params.get("device"), size)
    phase("Запись образа в %s" % device)
    run(["wipefs", "-a", device], timeout=120)
    digest = hashlib.sha256()
    done = 0
    last = 0.0
    try:
        fd = os.open(device, os.O_WRONLY | os.O_EXCL)
    except OSError as error:
        raise OpError("Раздел %s не открыт на запись: %s" % (device, error.strerror or error)) from None
    try:
        while done < size:
            data = os.read(stdin_fd, min(CHUNK, size - done))
            if not data:
                break
            view = memoryview(data)
            while view:
                written = os.write(fd, view)
                view = view[written:]
            digest.update(data)
            done += len(data)
            now = time.monotonic()
            if now - last >= 1.0:
                emit_progress(done, size)
                last = now
        os.fsync(fd)
    finally:
        os.close(fd)
    emit_progress(done, size)
    if done != size:
        raise OpError("Поток образа оборвался: записано %d из %d байт" % (done, size))
    if which("blockdev"):
        run(["blockdev", "--flushbufs", device], timeout=120, check=False)
    settle()
    info = blkid(device)
    return {"device": device, "bytes": done, "sha256": digest.hexdigest(), "fstype": info["fstype"],
            "label": info["label"], "uuid": info["uuid"]}


def install_block(op, prep, linux, initrd, kernel, initrds, args, env=None):
    """Пункт custom.cfg: подготовка (поиск /boot) и команды linux/initrd пункта работающего ядра.
    env - отметка «один раз» в файле окружения на разделе EFI: пункт становится пунктом по умолчанию,
    только если отметку удалось снять (прочитана обратно), иначе грузится обычная система."""
    lines = ["### BEGIN %s %s" % (INSTALL_TAG, op)]
    if env:
        var, entry = INSTALL_ESP_VAR, install_name(op)
        lines += ["insmod part_gpt", "insmod part_msdos", "insmod fat",
                  "if search --no-floppy --fs-uuid --set=dno_env %s; then" % env["uuid"],
                  "\tload_env -f ($dno_env)%s %s" % (env["grub_path"], var),
                  '\tif [ "${%s}" = "%s" ]; then' % (var, op),
                  "\t\tset %s=done" % var,
                  "\t\tsave_env -f ($dno_env)%s %s" % (env["grub_path"], var),
                  "\t\tset %s=" % var,
                  "\t\tload_env -f ($dno_env)%s %s" % (env["grub_path"], var),
                  '\t\tif [ "${%s}" = "done" ]; then' % var,
                  '\t\t\tset default="%s"' % entry,
                  "\t\tfi",
                  "\tfi",
                  "fi"]
    lines += ["menuentry 'dno-tool: установка системы' --unrestricted --id %s {" % install_name(op)]
    lines += ["\t" + line.strip() for line in prep]
    lines += ["\t%s %s %s" % (linux, kernel, args), "\t%s %s" % (initrd, " ".join(initrds)),
              "}", "### END %s %s" % (INSTALL_TAG, op)]
    return "\n".join(lines) + "\n"


def install_unset_next(tool, prefix):
    listed = run([tool, "list"], timeout=60, check=False).stdout if tool else ""
    for line in (listed or "").splitlines():
        if line.startswith("next_entry=" + prefix):
            run([tool, "-", "unset", "next_entry"], timeout=60, check=False)
            return True
    return False


def install_drop(op=""):
    """Убрать пункты установщика из custom.cfg, их next_entry и файлы в /boot (op="" - всех запусков)."""
    removed = []
    for path in install_dirs():
        if not op or posixpath.basename(path) == install_name(op):
            shutil.rmtree(path, ignore_errors=True)
            removed.append(path)
    directory = grub_dir()
    if directory:
        custom = posixpath.join(directory, "custom.cfg")
        text = read_text(custom)
        if ("### BEGIN %s " % INSTALL_TAG) in text:
            left = drop_grub_block(text, op, INSTALL_TAG)
            if left != text:
                if left.strip():
                    with open(custom, "w", encoding="utf-8") as handle:
                        handle.write(left)
                else:
                    os.unlink(custom)
                removed.append(custom)
        if install_unset_next(grub_tool("editenv"), install_name(op)):
            removed.append("next_entry")
    env = esp_env()
    if env and os.path.isfile(env["path"]):
        listed = run([grub_tool("editenv"), env["path"], "list"], timeout=60, check=False).stdout or ""
        if not op or "%s=%s" % (INSTALL_ESP_VAR, op) in listed or "%s=done" % INSTALL_ESP_VAR in listed:
            os.unlink(env["path"])
            removed.append(env["path"])
            try:
                os.rmdir(posixpath.dirname(env["path"]))
            except OSError:
                pass
    return removed


def install_boot(params):
    """Ядро и initrd установщика с раздела образа в /boot и одноразовый пункт GRUB с параметрами окна;
    метка UUID в параметрах заменяется UUID записанного раздела."""
    op = check_op(params.get("op"))
    device = install_device(params.get("device"))
    # Без ключей экрана установщик загружается с образа как есть (прямая загрузка ISO).
    screen = install_screen_files(params["screen"]) if params.get("screen") is not None else {}
    kernel_path = str(params.get("kernel") or "")
    initrds = params.get("initrd") or []
    if not INSTALL_PATH_RE.match(kernel_path) or not isinstance(initrds, list) or not initrds \
            or not all(isinstance(p, str) and INSTALL_PATH_RE.match(p) for p in initrds):
        raise OpError("Неверный путь ядра или initrd установщика")
    names = [posixpath.basename(kernel_path)] + [posixpath.basename(p) for p in initrds]
    if len(set(names)) != len(names) or not all(NAME_RE.match(n) for n in names):
        raise OpError("Неверные имена файлов установщика")
    info = blkid(device)
    if info["fstype"] != "iso9660":
        raise OpError("На %s нет образа ISO 9660 (%s)" % (device, info["fstype"] or "подпись не найдена"))
    # Сверка по UUID образа (дата из описателя): метку blkid может взять из описателя Joliet.
    expected = str(params.get("uuid") or "")
    if not info["uuid"]:
        raise OpError("У образа на %s нет UUID" % device)
    if expected and info["uuid"] != expected:
        raise OpError("На %s другой образ (UUID %s, а не %s)" % (device, info["uuid"], expected))
    args = str(params.get("args") or "").replace(INSTALL_UUID_MARK, info["uuid"])
    if not INSTALL_ARG_RE.match(args):
        raise OpError("Неверные параметры ядра установщика")
    kernel = agent_kernel()
    if kernel["reason"]:
        raise OpError(kernel["reason"])
    grub = grub_support(kernel, esp=True)
    if not grub["ok"]:
        raise OpError(grub["reason"])
    entry = grub_entry(read_text(posixpath.join(grub["dir"], "grub.cfg")), posixpath.basename(kernel["vmlinuz"]))
    if not entry:
        raise OpError("В меню GRUB нет пункта работающего ядра")
    prep, linux, running_kernel, initrd_command = entry
    install_drop()
    folder = install_name(op)
    target = posixpath.join(INSTALL_BOOT, folder)
    mount = posixpath.join(INSTALL_MOUNT, op)
    copied = 0
    phase("Копирование ядра установщика в /boot")
    try:
        with TempMount(device, mount, "ro", "iso9660") as top:
            sources = [posixpath.join(top, p.lstrip("/")) for p in [kernel_path] + list(initrds)]
            need = 0
            for path in sources:
                if not os.path.isfile(path):
                    raise OpError("На образе нет %s" % path[len(top):])
                need += os.path.getsize(path)
            if shutil.disk_usage(INSTALL_BOOT).free < need + INSTALL_SPARE:
                raise OpError("В /boot мало места для ядра установщика: нужно %d МиБ" % ((need + INSTALL_SPARE) // MIB))
            os.makedirs(target, 0o700, exist_ok=True)
            for path, name in zip(sources, names):
                shutil.copyfile(path, posixpath.join(target, name))
                os.chmod(posixpath.join(target, name), 0o600)
                copied += os.path.getsize(path)
        initrd_names = names[1:]
        # Свой initrd после initrd образа: экран установщика по TLS, хуки образа в памяти (действуют только
        # с rd.live.ram) и журнал установщика на /boot хоста.
        log_arg = install_log_target()
        if log_arg:
            args = (args + " " + log_arg).strip()
        files = {INSTALL_LOG_HOOK: (INSTALL_LOG_HOOK_SCRIPT.encode("ascii"), 0o644),
                 INSTALL_LOG_RUN: (INSTALL_LOG_SCRIPT.encode("ascii"), 0o755),
                 INSTALL_LOG_UNIT: (INSTALL_LOG_UNIT_TEXT.encode("ascii"), 0o644)}
        files.update(screen)
        if params.get("ram"):
            files[INSTALL_RAM_HOOK] = (INSTALL_RAM_SCRIPT.encode("ascii"), 0o644)
            files[INSTALL_RAM_RELEASE_HOOK] = (INSTALL_RAM_RELEASE_SCRIPT.encode("ascii"), 0o644)
        path = posixpath.join(target, INSTALL_RAM_INITRD)
        with open(path, "wb") as handle:
            handle.write(newc_archive(files))
        os.chmod(path, 0o600)
        initrd_names = initrd_names + [INSTALL_RAM_INITRD]
        run(["sync"], timeout=120, check=False)
        base = posixpath.dirname(running_kernel).rstrip("/")
        grub_kernel = "%s/%s/%s" % (base, folder, names[0])
        grub_initrds = ["%s/%s/%s" % (base, folder, n) for n in initrd_names]
        custom = posixpath.join(grub["dir"], "custom.cfg")
        original = drop_grub_block(read_text(custom), "", INSTALL_TAG)
        with open(custom, "w", encoding="utf-8") as handle:
            handle.write(original + ("" if not original or original.endswith("\n") else "\n")
                         + install_block(op, prep, linux, initrd_command, grub_kernel, grub_initrds, args,
                                         grub.get("env")))
        entry_id = install_name(op)
        env = grub.get("env")
        if env:
            # Отметка «один раз» на разделе EFI: GRUB снимает её сам перед загрузкой пункта.
            os.makedirs(posixpath.dirname(env["path"]), exist_ok=True)
            tool = grub_tool("editenv")
            if os.path.isfile(env["path"]):
                os.unlink(env["path"])
            run([tool, env["path"], "create"], timeout=60)
            run([tool, env["path"], "set", "%s=%s" % (INSTALL_ESP_VAR, op)], timeout=60)
            run(["sync"], timeout=120, check=False)
            listed = run([tool, env["path"], "list"], timeout=60, check=False).stdout or ""
            if "%s=%s" % (INSTALL_ESP_VAR, op) not in listed:
                raise OpError("Отметка одноразового пункта на разделе EFI не записалась")
        else:
            run([grub_tool("reboot"), entry_id], timeout=60)
            listed = run([grub_tool("editenv"), "list"], timeout=60, check=False).stdout or ""
            if "next_entry=" + entry_id not in listed:
                raise OpError("GRUB не принял одноразовый пункт установщика")
    except Exception:
        install_drop(op)
        raise
    return {"op": op, "entry": entry_id, "uuid": info["uuid"], "label": info["label"], "bytes": copied,
            "kernel": grub_kernel, "args": args}


def install_cleanup(params):
    op = str(params.get("op") or "")
    if op:
        check_op(op)
    return {"removed": install_drop(op)}


# --- Меню GRUB установленной системы (DNO Recovery) ---------------------------------------------
# Здесь только чтение и запись файлов: разбор и новые тексты - core/hosts/partitions/grub.py.

GRUB_DIRS = ("boot/grub2", "boot/grub")
GRUB_BACKUP_DIR = "dno-backup"
GRUB_BACKUPS = 5
GRUB_BACKUP_RE = re.compile(r"^(\d{4,})-\d{8}-\d{6}$")
GRUB_FILE_MAX = 4 * MIB
GRUB_ROOT_FS = ("ext2", "ext3", "ext4", "xfs", "btrfs")
GRUB_LOCKED_FS = {"LVM2_member": "LVM", "crypto_LUKS": "LUKS", "linux_raid_member": "RAID"}
GRUB_ENV_MARK = b"# GRUB Environment Block\n"
GRUB_PATH = "/usr/sbin:/usr/bin:/sbin:/bin"
# Программы системы работают в её корне и в своём пространстве точек подключения: всё, что здесь подключено,
# исчезает вместе с процессом, а подключения самого Recovery не меняются. Окружение программы передаётся отдельно:
# Python без языка системы сам дописывает в своё LC_CTYPE=C.UTF-8, и перевод названий в МОС 12 пропадал.
GRUB_CHROOT_SOURCE = '''
import json, os, subprocess, sys
root, steps, command, env = json.loads(sys.argv[1])
os.unshare(os.CLONE_NEWNS)
subprocess.run(["mount", "--make-rprivate", "/"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
with open("/proc/self/mountinfo") as handle:
    if any(" shared:" in line for line in handle):
        sys.exit("mount: --make-rprivate")
for step in steps:
    if step[0] == "mkdir":
        os.makedirs(step[1], exist_ok=True)
    else:
        subprocess.run(["mount"] + step, check=True, stdout=subprocess.DEVNULL)
os.chroot(root)
os.chdir("/")
os.execvpe(command[0], command, env)
'''


def in_root(root, path):
    """Настоящий путь файла внутри корня системы: ссылки, в том числе абсолютные, разбираются так, как их видит
    сама система, и не выводят за её корень."""
    parts = [p for p in path.split("/") if p not in ("", ".")]
    done = []
    links = 0
    while parts:
        part = parts.pop(0)
        if part == "..":
            done = done[:-1]
            continue
        current = posixpath.join(root, *(done + [part]))
        if os.path.islink(current):
            links += 1
            if links > 40:
                raise OpError("Слишком много ссылок: %s" % path)
            target = os.readlink(current)
            if target.startswith("/"):
                done = []
            parts = [p for p in target.split("/") if p not in ("", ".")] + parts
            continue
        done.append(part)
    return posixpath.join(root, *done)


class GrubSystem:
    """Корень системы root ({uuid, fstype, subvol}) с её /boot, подключённый на время. write - для записи;
    extra - ещё точки fstab, только для чтения (в них программы grub2-mkconfig)."""

    def __init__(self, root, write=False, extra=()):
        self.root, self.write, self.extra = root or {}, write, tuple(extra)
        self.fstab = SystemFstab(write=write, root=self.root)
        self.points = []

    def __enter__(self):
        if agent_config() is None or not self.root.get("uuid"):
            raise OpError("Меню GRUB правится только в DNO Recovery для выбранной системы")
        path = self.fstab.__enter__()
        if not path:
            raise OpError("Корень системы не подключился: %s" % self.fstab.error)
        top = posixpath.dirname(posixpath.dirname(path))
        try:
            entries = parse_fstab(read_text(in_root(top, "etc/fstab")))
            for point in ("/boot",) + self.extra:
                self.attach(top, entries, point)
        except BaseException:
            self.__exit__()
            raise
        return top

    def attach(self, top, entries, point):
        """Без своего /boot правка ушла бы в пустой каталог корня, поэтому сбой подключения - отказ."""
        entry = next((e for e in entries if e["file"].rstrip("/") == point), None)
        if entry is None:
            return
        device = resolve_spec(entry["spec"])
        if not device:
            raise OpError("Не найден раздел %s из /etc/fstab (%s)" % (point, entry["spec"]))
        options = ["rw" if self.write and point == "/boot" else "ro"]
        options += [o for o in entry["options"].split(",") if o.startswith(("subvol=", "subvolid="))]
        target = in_root(top, point)
        run(["mount", "-o", ",".join(options), device, target], timeout=120)
        self.points.append(target)

    def __exit__(self, *exc):
        while self.points:
            target = self.points.pop()
            if run(["umount", target], timeout=120, check=False).returncode != 0:
                run(["umount", "-l", target], timeout=60, check=False)
        self.fstab.__exit__(*exc)


def grub_systems():
    """Установленные системы, корень которых читается: {systems: [{uuid, fstype, subvol, device, name, own, reason}],
    skipped: разделы LVM, LUKS и RAID}. Поиск ничего не пишет на диски, даже журнал ФС."""
    own = (agent_config() or {}).get("root") or {}
    nodes = [n for n in lsblk_nodes() if n["type"] == "part"]
    systems, skipped = [], []
    scratch = posixpath.join(RUN_DIR, "grub-%d" % os.getpid())
    for node in nodes:
        fstype, uuid = node["fstype"], node["uuid"]
        if fstype in GRUB_LOCKED_FS:
            skipped.append("%s (%s)" % (node["path"], GRUB_LOCKED_FS[fstype]))
        if fstype not in GRUB_ROOT_FS or not uuid or device_busy(node["path"]):
            continue
        mine = str(own.get("uuid") or "").lower() == uuid.lower()
        names = [""]
        if fstype == "btrfs":
            # Подтом корня: из настроек Recovery, по умолчанию или с обычным именем.
            names = ([own["subvol"].strip("/")] if mine and own.get("subvol") else []) + ["", "root", "@"]
        seen = set()
        for name in names:
            options = ro_mount_options(fstype) + (",subvol=" + name if name else "")
            try:
                with TempMount(node["path"], scratch, options, fstype) as top:
                    mount = next((m for m in parse_mountinfo(read_text("/proc/self/mountinfo"))
                                  if m["target"] == scratch), None)
                    subvol = mount["root"].strip("/") if mount and fstype == "btrfs" else ""
                    release = read_text(in_root(top, "etc/os-release"))
                    if subvol in seen or not release or not os.path.isfile(in_root(top, "etc/fstab")):
                        continue
                    seen.add(subvol)
                    title = re.search(r"^PRETTY_NAME=[\"']?([^\"'\n]+)", release, re.M)
                    hostname = read_text(in_root(top, "etc/hostname")).strip()
            except OpError:
                continue
            twins = [n["path"] for n in nodes if n["uuid"] == uuid]
            systems.append({
                "uuid": uuid.lower(), "fstype": fstype, "subvol": subvol, "device": node["path"],
                "name": (title.group(1) if title else "Linux") + (" (%s)" % hostname if hostname else ""),
                "own": mine and subvol == str(own.get("subvol") or "").strip("/"),
                "reason": "Один UUID у разделов %s: непонятно, какой из них менять" % ", ".join(twins)
                if len(twins) > 1 else ""})
    systems.sort(key=lambda s: not s["own"])
    return {"systems": systems, "skipped": skipped}


def grub_bytes(path):
    """Содержимое файла настроек; None - файла нет."""
    try:
        if os.path.getsize(path) > GRUB_FILE_MAX:
            raise OpError("Слишком большой файл %s" % posixpath.basename(path))
        with open(path, "rb") as handle:
            return handle.read()
    except FileNotFoundError:
        return None


def grub_paths(top):
    """Каталог настроек GRUB и пути файлов, которые правит консоль."""
    folder = next((d for d in GRUB_DIRS if os.path.isfile(in_root(top, d + "/grub.cfg"))), None) or \
        next((d for d in GRUB_DIRS if os.path.isdir(in_root(top, d))), None)
    if folder is None:
        raise OpError("В системе нет настроек GRUB (/boot/grub2)")
    return in_root(top, folder), {"cfg": in_root(top, folder + "/grub.cfg"), "env": in_root(top, folder + "/grubenv"),
                                  "defaults": in_root(top, "etc/default/grub")}


def grub_files(paths):
    result = {}
    for name, path in paths.items():
        data = grub_bytes(path)
        result[name] = None if data is None else data.decode("utf-8", "surrogateescape")
    return result


def grub_program(top, name):
    """Программа GRUB системы (grub2-mkconfig или grub-mkconfig): путь внутри её корня или пусто."""
    for prefix in ("grub2-", "grub-"):
        for folder in GRUB_PATH.split(":"):
            if os.path.isfile(in_root(top, posixpath.join(folder, prefix + name))):
                return posixpath.join(folder, prefix + name)
    return ""


def grub_copies(folder, partial=False):
    """Копии прежних настроек, новые первыми: [{id, time, title, size}]. partial - вместе с неполными (сбой
    питания посреди записи): вернуть такую нельзя, только удалить."""
    base = posixpath.join(folder, GRUB_BACKUP_DIR)
    try:
        names = [n for n in os.listdir(base) if GRUB_BACKUP_RE.match(n)]
    except OSError:
        return []
    result = []
    for name in sorted(names, key=lambda n: int(n.split("-")[0]), reverse=True):
        path = posixpath.join(base, name)
        about = read_json(posixpath.join(path, "info.json"))
        if not about and not partial:
            continue
        try:
            size = sum(os.path.getsize(posixpath.join(path, n)) for n in os.listdir(path))
        except OSError:
            size = 0
        stamp = name.split("-", 1)[1]
        about = about or {"time": "%s-%s-%s %s:%s" % (stamp[:4], stamp[4:6], stamp[6:8], stamp[9:11], stamp[11:13]),
                          "title": "Неполная копия"}
        result.append({"id": name, "time": str(about.get("time") or ""), "title": str(about.get("title") or ""),
                       "size": size})
    return result


def grub_drop(folder, ids, removed):
    """Удалить копии по номерам, удалённые дописываются в removed. Копии уже нет - не ошибка."""
    if not all(GRUB_BACKUP_RE.match(str(name)) for name in ids):
        raise OpError("Неверный номер копии")
    base = posixpath.join(folder, GRUB_BACKUP_DIR)
    for name in ids:
        path = posixpath.join(base, name)
        if os.path.isdir(path) and not os.path.islink(path):
            shutil.rmtree(path)
            removed.append(name)
    if os.path.isdir(base) and not os.listdir(base):
        os.rmdir(base)
    os.sync()


def grub_esp_menu(top):
    """Полное меню на разделе EFI вместо файла, который только открывает /boot: правка /boot не подействовала бы."""
    entry = next((e for e in parse_fstab(read_text(in_root(top, "etc/fstab")))
                  if e["file"].rstrip("/") in ("/boot/efi", "/efi")), None)
    device = resolve_spec(entry["spec"]) if entry else ""
    if not device:
        return ""
    try:
        with TempMount(device, posixpath.join(RUN_DIR, "grub-esp-%d" % os.getpid()), "ro", "vfat") as esp:
            base = posixpath.join(esp, "EFI")
            for name in sorted(os.listdir(base)) if os.path.isdir(base) else []:
                if re.search(r"^\s*menuentry\s", read_text(posixpath.join(base, name, "grub.cfg")), re.M):
                    return "EFI/%s/grub.cfg" % name
    except OpError:
        pass
    return ""


def grub_read(root):
    """Настройки GRUB системы root: тексты файлов и всё, что нужно для проверки новых."""
    with GrubSystem(root) as top:
        folder, paths = grub_paths(top)
        fstype, source = mount_info(folder)
        writable = grub_writable(fstype, source)
        place = fstype if fstype in ("btrfs", "zfs") else "LVM или RAID"
        return {"root": root, "files": grub_files(paths), "boot": sorted(os.listdir(in_root(top, "boot"))),
                "env_writable": writable, "env_reason": "" if writable else
                "Настройки GRUB на %s: GRUB не сбросит отметку, и пункт загружался бы каждый раз" % place,
                "mkconfig": grub_program(top, "mkconfig"), "copies": grub_copies(folder), "esp_menu": grub_esp_menu(top)}


def grub_chroot(top, command, steps=(), env=None, stdin=b"", timeout=120):
    """Программа системы в её корне: (код, вывод, сообщения). По тайм-ауту завершаются и её дочерние процессы."""
    if not hasattr(os, "unshare"):
        raise OpError("Запуск программ системы доступен только в DNO Recovery")
    env = dict(env or {"LC_ALL": "C"}, PATH=GRUB_PATH, HOME="/root", TERM="linux")
    process = subprocess.Popen(
        [sys.executable or "/usr/bin/python3", "-I", "-c", GRUB_CHROOT_SOURCE,
         json.dumps([top, list(steps), command, env])], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, start_new_session=True, env={"PATH": GRUB_PATH, "LC_ALL": "C"})
    try:
        out, err = process.communicate(stdin, timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.communicate()
        raise OpError("%s не завершился за %d с" % (command[0], timeout))
    return process.returncode, out, err.decode("utf-8", "replace")


def grub_locale(top):
    """Язык системы: генератор МОС пишет его в параметры ядра (lang=) и в названия пунктов."""
    env = {}
    for line in read_text(in_root(top, "etc/locale.conf")).splitlines():
        match = re.match(r"^\s*(LANG|LANGUAGE|LC_[A-Z]+)=[\"']?([A-Za-z0-9_.@:-]+)[\"']?\s*$", line)
        if match:
            env[match.group(1)] = match.group(2)
    return env


def grub_swaps(top):
    """Подкачка системы в виде swapon --show=PRIO,NAME,TYPE. Генератор МОС берёт из него resume=, а в Recovery
    подкачка выключена. Включать её нельзя: swapon стирает образ гибернации."""
    lines, free = [], -2
    for entry in parse_fstab(read_text(in_root(top, "etc/fstab"))):
        if entry["vfstype"] != "swap":
            continue
        match = re.search(r"(?:^|,)pri=(\d+)", entry["options"])
        level = int(match.group(1)) if match else free
        if not match:
            free -= 1
        device = resolve_spec(entry["spec"])
        if device:
            lines.append("%d %s partition" % (level, device))
        elif device is None and os.path.isfile(in_root(top, entry["spec"])):
            lines.append("%d %s file" % (level, entry["spec"]))
    return lines


def grub_generate(root):
    """Новое меню от grub2-mkconfig самой системы. Корень и /boot подключены только для чтения: на диск ничего
    не пишется, пока меню не проверено и не подтверждено. Ответ - {text, log}."""
    with GrubSystem(root, extra=("/usr", "/var")) as top:
        tool = grub_program(top, "mkconfig")
        if not tool:
            raise OpError("В системе нет grub2-mkconfig")
        shim = posixpath.join(RUN_DIR, "grub-swapon-%d" % os.getpid())
        steps = [["-t", "tmpfs", "tmpfs", in_root(top, "run")], ["-t", "tmpfs", "tmpfs", in_root(top, "tmp")],
                 ["--rbind", "/dev", in_root(top, "dev")], ["-t", "proc", "proc", in_root(top, "proc")],
                 ["--rbind", "/sys", in_root(top, "sys")]]
        # os-prober подключает другие системы в /var/lib/os-prober.
        if os.path.isdir(in_root(top, "var/lib")):
            steps += [["-t", "tmpfs", "tmpfs", in_root(top, "var/lib")],
                      ["mkdir", posixpath.join(in_root(top, "var/lib"), "os-prober")]]
        if os.path.isdir("/run/udev"):
            point = posixpath.join(in_root(top, "run"), "udev")
            steps += [["mkdir", point], ["--bind", "/run/udev", point]]
        swapon = in_root(top, "sbin/swapon")
        os.makedirs(RUN_DIR, 0o700, exist_ok=True)
        try:
            if os.path.isfile(swapon):
                with open(shim, "w", encoding="utf-8") as handle:
                    handle.write("#!/bin/sh\ncat <<'EOF'\n%sEOF\n" % "".join(s + "\n" for s in grub_swaps(top)))
                os.chmod(shim, 0o755)
                steps.append(["--bind", shim, swapon])
            code, out, err = grub_chroot(top, [tool], steps, grub_locale(top), timeout=900)
        finally:
            if os.path.exists(shim):
                os.unlink(shim)
        log = [line for line in err.splitlines() if line.strip()]
        if code != 0:
            raise OpError("%s: %s" % (posixpath.basename(tool), " ".join(log[-3:]) or "код %d" % code))
        return {"text": out.decode("utf-8", "surrogateescape"), "log": log}


def grub_put(path, data):
    """Заменить файл целиком: сбой питания оставляет прежний или новый, но не половину. Права, владелец и
    метка SELinux - прежние."""
    tmp = path + ".dno-new"
    try:
        with open(tmp, "wb") as handle:
            os.chmod(tmp, 0o600)
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        if os.path.exists(path):
            old = os.stat(path)
            os.chown(tmp, old.st_uid, old.st_gid)
            shutil.copystat(path, tmp)
            os.utime(tmp)
        os.replace(tmp, path)
    except BaseException:
        if os.path.exists(tmp):
            os.unlink(tmp)
        raise


def grub_backup(folder, old, title):
    """Копия прежних файлов в <каталог GRUB>/dno-backup: вернуть их можно и после перезагрузки."""
    base = posixpath.join(folder, GRUB_BACKUP_DIR)
    os.makedirs(base, 0o700, exist_ok=True)
    numbers = [int(n.split("-")[0]) for n in os.listdir(base) if GRUB_BACKUP_RE.match(n)]
    path = posixpath.join(base, "%04d-%s" % (max(numbers or [0]) + 1, time.strftime("%Y%m%d-%H%M%S")))
    os.mkdir(path, 0o700)
    for name, data in old.items():
        if data is not None:
            grub_put(posixpath.join(path, name), data)
    about = {"title": title, "time": time.strftime("%Y-%m-%d %H:%M"),
             "files": sorted(name for name in old if old[name] is not None)}
    grub_put(posixpath.join(path, "info.json"), json.dumps(about, ensure_ascii=False).encode("utf-8"))
    return path


def grub_copy(root, copy):
    """Тексты файлов копии: {cfg, env, defaults}, None - файла тогда не было."""
    if not GRUB_BACKUP_RE.match(str(copy)):
        raise OpError("Неверный номер копии")
    with GrubSystem(root) as top:
        path = posixpath.join(grub_paths(top)[0], GRUB_BACKUP_DIR, copy)
        about = read_json(posixpath.join(path, "info.json"))
        if not about:
            raise OpError("Копия настроек GRUB не читается")
        result = grub_files({name: posixpath.join(path, name) for name in ("cfg", "env", "defaults")})
        if sorted(name for name in result if result[name] is not None) != about.get("files"):
            raise OpError("Копия настроек GRUB неполная")
        return result


def no_hibernation():
    """Отказ перед записью на диск установленной системы, если она в гибернации."""
    if any(n["fstype"] == "swsuspend" for n in lsblk_nodes()):
        raise OpError("Система в гибернации: запись на её диск испортит данные. Загрузите её и выключите обычным "
                      "образом")


def grub_write(root, files, seen, title):
    """Записать настройки GRUB: files - {cfg, env, defaults} (текст или None - файла не должно быть), seen - тексты,
    по которым составлен план. Прежние файлы остаются копией; сбой записи возвращает их на место."""
    new = {name: None if text is None else text.encode("utf-8", "surrogateescape") for name, text in files.items()}
    if not new or not set(new) <= {"cfg", "env", "defaults"}:
        raise OpError("Нет изменений настроек GRUB")
    if new.get("env") is not None and (len(new["env"]) < 1024 or not new["env"].startswith(GRUB_ENV_MARK)):
        raise OpError("Неверный блок окружения GRUB")
    no_hibernation()
    with GrubSystem(root, write=True) as top:
        folder, paths = grub_paths(top)
        if grub_files(paths) != seen:
            raise OpError("Настройки GRUB изменились: перечитайте их")
        checker = grub_program(top, "script-check")
        if new.get("cfg") is not None and checker:
            code, _out, err = grub_chroot(top, [checker], stdin=new["cfg"])
            if code != 0:
                raise OpError("В новом grub.cfg ошибка: %s" % " ".join(err.split("\n")[:3]))
        old = {name: grub_bytes(path) for name, path in paths.items()}
        need = sum(len(data) for data in list(old.values()) + list(new.values()) if data) + MIB
        if shutil.disk_usage(folder).free < need:
            raise OpError("В /boot мало места: нужно %d КиБ" % (need // 1024))
        copy = grub_backup(folder, old, title)
        os.sync()
        done = []
        try:
            for name in ("defaults", "cfg", "env"):
                if name not in new or new[name] == old[name]:
                    continue
                done.append(name)
                if new[name] is None:
                    os.unlink(paths[name])
                else:
                    grub_put(paths[name], new[name])
            os.sync()
            if any(grub_bytes(paths[name]) != new[name] for name in done):
                raise OpError("Записанные настройки GRUB не совпали с новыми")
        except BaseException as error:
            try:
                for name in reversed(done):
                    if old[name] is not None:
                        grub_put(paths[name], old[name])
                    elif os.path.exists(paths[name]):
                        os.unlink(paths[name])
                os.sync()
            except OSError as failed:
                # Копия остаётся: прежние файлы только в ней.
                raise OpError("%s. Прежние настройки GRUB не вернулись (%s), они в папке %s системы"
                              % (error, failed, copy[len(top):]))
            shutil.rmtree(copy, ignore_errors=True)
            raise
        for item in grub_copies(folder)[GRUB_BACKUPS:]:
            shutil.rmtree(posixpath.join(folder, GRUB_BACKUP_DIR, item["id"]), ignore_errors=True)
        return {"copy": posixpath.basename(copy), "files": done}


# --- Точка входа ------------------------------------------------------------------------------


RECOVERY_EFI = r"\EFI\DNO\recovery.efi"
RECOVERY_LABEL = "DNO Recovery"
# Владелец папки EFI/DNO в recovery.json: чужую папку с тем же именем программа не трогает.
RECOVERY_OWNER = "DNO Recovery 1"


def recovery_uki(header):
    """Проверка формата x86-64 UKI до замены файла на ESP."""
    if len(header) < 64 or header[:2] != b"MZ":
        return False
    pe = struct.unpack_from("<I", header, 60)[0]
    if pe + 94 > len(header) or header[pe:pe + 6] != b"PE\0\0\x64\x86":
        return False
    count = struct.unpack_from("<H", header, pe + 6)[0]
    offset = pe + 24 + struct.unpack_from("<H", header, pe + 20)[0]
    names = {header[i:i + 8].rstrip(b"\0") for i in range(offset, min(len(header), offset + 40 * count), 40)}
    return header[pe + 92:pe + 94] == b"\x0a\0" and {b".linux", b".initrd", b".osrel"} <= names


def recovery_digest(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for data in iter(lambda: handle.read(MIB), b""):
            digest.update(data)
    return digest.hexdigest()


def recovery_required(size):
    """Размер образа с резервом на ESP. Рабочая версия остаётся на месте до проверки."""
    return size + 8 * MIB


def recovery_store(folder, params, stream):
    """Новый образ до проверки не затрагивает рабочую версию."""
    size = int(params["size"])
    if not 0 < size <= 1024 * MIB or shutil.disk_usage(folder).free < recovery_required(size):
        raise OpError("На ESP не хватает места для нового образа и резерва 8 МиБ")
    target = posixpath.join(folder, "recovery.efi")
    tmp = target + "." + check_op(params["op"])
    digest = hashlib.sha256()
    handle = open(tmp, "xb")
    try:
        with handle:
            while size:
                data = stream.read(min(size, MIB))
                if not data:
                    raise OpError("Передача Recovery оборвалась")
                handle.write(data)
                digest.update(data)
                size -= len(data)
            handle.flush()
            os.fsync(handle.fileno())
        with open(tmp, "rb") as reader:
            if not recovery_uki(reader.read(65536)):
                raise OpError("Ожидался загрузочный образ UKI x86-64")
        if digest.hexdigest() != params["sha256"] or recovery_digest(tmp) != params["sha256"]:
            raise OpError("Не совпала контрольная сумма Recovery")
        if os.path.exists(target):
            os.replace(target, target + ".previous")
        try:
            os.replace(tmp, target)
        except OSError:
            if os.path.exists(target + ".previous"):
                os.replace(target + ".previous", target)
            raise
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def dhcp_client_id(dev, mac, root="/"):
    """Идентификатор клиента DHCP (опция 61), с которым система получает адрес: hex без разделителей, "none" -
    система его не отправляет, "" - не известно. Recovery отправляет тот же: сервер DHCP различает клиентов по
    нему, и с другим идентификатором Recovery получал бы новый адрес."""
    import glob

    def newest(pattern):
        files = glob.glob(os.path.join(root, pattern))
        return max(files, key=os.path.getmtime) if files else ""

    def hex_id(text):
        text = text.strip().strip('"').lower()
        if text in ("hardware", "mac", "perm-mac"):
            return "01" + mac.replace(":", "").lower() if re.fullmatch(r"(?:[0-9a-f]{2}:){5}[0-9a-f]{2}", mac.lower()) \
                else ""
        parts = text.split(":")
        if len(parts) >= 2 and all(re.fullmatch(r"[0-9a-f]{1,2}", part) for part in parts):
            return "".join(part.zfill(2) for part in parts)
        return ""

    nm = "var/lib/NetworkManager"
    if newest(os.path.join(nm, "dhclient-*%s.lease" % dev)):
        # dhclient (так NetworkManager настроен в МОС): идентификатор только из явного send.
        for path in (os.path.join(root, nm, "dhclient-%s.conf" % dev), os.path.join(root, "etc/dhcp/dhclient.conf"),
                     os.path.join(root, "etc/dhcp/dhclient-%s.conf" % dev)):
            found = re.search(r"(?m)^\s*send\s+dhcp-client-identifier\s+(?:=\s*)?([^;]+);", read_text(path))
            if found:
                return hex_id(found.group(1))
        return "none"
    lease = newest(os.path.join(nm, "internal-*-%s.lease" % dev))
    if lease:
        # Встроенный клиент NetworkManager: по умолчанию 01 и MAC, иначе ipv4.dhcp-client-id подключения.
        uuid = os.path.basename(lease)[len("internal-"):-len("-%s.lease" % dev)]
        value = ""
        if which("nmcli"):
            reply = run(["nmcli", "-g", "ipv4.dhcp-client-id", "connection", "show", uuid], timeout=10, check=False)
            value = reply.stdout.strip() if not reply.returncode else ""
        return hex_id(value or "mac")
    index = read_text(os.path.join(root, "sys/class/net/%s/ifindex" % dev)).strip()
    found = re.search(r"(?m)^CLIENTID=([0-9A-Fa-f]+)\s*$", read_text(os.path.join(root, "run/systemd/netif/leases", index))) \
        if index else None
    return found.group(1).lower() if found else ""


def recovery_network(peer):
    """Снимок провода до перезагрузки. У маршрута к ядру и маршрута по умолчанию шлюзы могут отличаться."""
    import ipaddress

    route = ip_json(["route", "get", peer])
    if not route or not route[0].get("dev"):
        raise OpError("Нет маршрута к ядру")
    net = agent_network(peer, "DNO Recovery")
    if not net["ok"]:
        raise OpError(net["reason"])
    dev = net["dev"]
    if dev != route[0]["dev"] or route[0].get("prefsrc", net["address"]) != net["address"]:
        raise OpError("Изменился маршрут к ядру")
    default = ip_json(["route", "show", "default", "dev", dev])
    net["gateway"] = str(default[0].get("gateway") or "") if default else ""
    net["peer"] = peer
    net["via"] = str(route[0].get("gateway") or "")
    net["dns"] = []
    addresses = ip_json(["addr", "show", "dev", dev])
    item = next((a for link in addresses for a in link.get("addr_info", []) if a.get("local") == net["address"]), {})
    net["dhcp"] = bool(item.get("dynamic") or item.get("protocol") == "dhcp")
    if net["dhcp"]:
        net["client_id"] = dhcp_client_id(dev, net.get("cloned_mac") or net.get("mac") or "")
    servers = re.findall(r"(?m)^\s*nameserver\s+([0-9.]+)", read_text("/etc/resolv.conf"))
    if which("nmcli"):
        reply = run(["nmcli", "-g", "IP4.DNS", "device", "show", dev], timeout=10, check=False)
        if not reply.returncode:
            servers = reply.stdout.split() + servers
    for server in servers:
        try:
            addr = ipaddress.IPv4Address(server)
        except ValueError:
            continue
        if not addr.is_loopback and server not in net["dns"]:
            net["dns"].append(server)
    return net


RECOVERY_CONF = "recovery.conf"


def read_recovery_conf(path):
    """Настройки рядом с EFI. При ошибке удалённый вход закрыт, локальное меню доступно."""
    import configparser
    import ipaddress
    import ssl

    doc = configparser.ConfigParser(interpolation=None)
    try:
        with open(path, encoding="utf-8-sig") as file:
            text = file.read(16385)
        if len(text) > 16384:
            raise ValueError("Слишком большой recovery.conf")
        doc.read_string(text)
        core = doc["core"]
        peer = core.get("address", "").strip()
        if peer:
            address = ipaddress.IPv4Address(peer)
            if address.is_loopback or address.is_multicast or address.is_unspecified:
                raise ValueError("Неверный IPv4 ядра")
        port = core.getint("port")
        if not port or not 1 <= port <= 65535:
            raise ValueError("Неверный порт ядра")
        # Порт экрана консоли (порт VNC хоста: на нём же kmsvnc системы и установщик ISO).
        screen_port = core.getint("screen_port", fallback=5900)
        if not 1 <= screen_port <= 65535:
            raise ValueError("Неверный порт экрана")
        cert = core["public_key_cert"]
        ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT).load_verify_locations(cadata=base64.b64decode(cert, validate=True))
        net = dict(doc["network"]) if doc.has_section("network") else {}
        if net:
            net.update(peer=peer, dhcp=doc.getboolean("network", "dhcp"), dns=net.get("dns", "").split(),
                       prefix=doc.getint("network", "prefix"))
            if not re.fullmatch(r"|none|(?:[0-9a-f]{2}){2,64}", net.get("client_id", "")):
                raise ValueError("Неверный идентификатор клиента DHCP")
        password = doc.get("console", "password", fallback="").strip()
        if len(password) > 512:
            raise ValueError("Неверный пароль консоли")
        mode = doc.get("session", "mode", fallback="").strip()
        job = doc.get("session", "job", fallback="").strip()
        if mode not in ("", "operator", "job") or (job and not re.match(r"^[0-9A-Za-z_-]{1,64}$", job)):
            raise ValueError("Неверный раздел [session]")
        result = dict(peer=peer, port=port, screen_port=screen_port, public_key_cert=cert, network=net, password=password,
                      root=dict(doc["root"]) if doc.has_section("root") else {},
                      expires=doc.getint("session", "expires", fallback=0),
                      rtc=doc.getint("session", "rtc", fallback=0))
        # Вид загрузки и задание - только у загрузки оператора по BootNext (старый профиль их не знает).
        if mode:
            result["mode"] = mode
        if job:
            result["job"] = job
        return result
    except (OSError, ValueError, KeyError, configparser.Error) as error:
        raise OpError("Не удалось прочитать recovery.conf: " + str(error)) from error


def write_recovery_conf(path, cfg):
    """Проверяем временный файл перед заменой действующих настроек на ESP."""
    import configparser

    doc = configparser.ConfigParser(interpolation=None)
    doc["core"] = dict(address=cfg["peer"], port=str(cfg["port"]), public_key_cert=cfg["public_key_cert"])
    # Порт экрана пишется, только если он не 5900: профиль с портом по умолчанию не меняется.
    if cfg.get("screen_port", 5900) != 5900:
        doc["core"]["screen_port"] = str(cfg["screen_port"])
    net = cfg.get("network")
    if net:
        doc["network"] = {key: str(net[key]) for key in ("dev", "mac", "cloned_mac", "dhcp", "address",
                                                         "prefix", "gateway", "via", "client_id") if key in net}
        doc["network"]["dns"] = " ".join(net["dns"])
    if cfg.get("root"):
        doc["root"] = cfg["root"]
    if cfg.get("password"):
        doc["console"] = {"password": cfg["password"]}
    if cfg.get("expires"):
        doc["session"] = {"expires": str(cfg["expires"])}
        if cfg.get("rtc"):
            doc["session"]["rtc"] = str(cfg["rtc"])
        # Вид однократного входа: operator - сеанс оператора, job - задание (job - его номер).
        # Recovery прежней сборки этих ключей не читает и открывает сеанс оператора.
        if cfg.get("mode"):
            doc["session"]["mode"] = cfg["mode"]
        if cfg.get("job"):
            doc["session"]["job"] = cfg["job"]
    tmp = "%s.%d.tmp" % (path, os.getpid())
    try:
        with open(tmp, "w", encoding="utf-8", newline="\n") as file:
            doc.write(file)
            file.flush()
            os.fsync(file.fileno())
        read_recovery_conf(tmp)
        os.replace(tmp, path)
    finally:
        if os.path.isfile(tmp):
            os.unlink(tmp)


def check_console_password(stored, plain):
    """Пароль консоли Recovery, загруженного вручную, по хэшу ядра (scrypt$n$r$p$соль$хэш)."""
    import hmac

    try:
        algo, n, r, p, salt, digest = stored.split("$")
        if algo != "scrypt" or not plain:
            return False
        expected = base64.b64decode(digest)
        actual = hashlib.scrypt(plain.encode("utf-8"), salt=base64.b64decode(salt), n=int(n), r=int(r), p=int(p),
                                dklen=len(expected), maxmem=128 * 1024 * 1024)
    except (ValueError, TypeError, AttributeError, MemoryError):
        return False
    return hmac.compare_digest(actual, expected)


def rtc_seconds():
    """Показание аппаратных часов как есть (секунды, будто часы идут в UTC), 0 - часов нет.

    Сверка входа оператора идёт по этим часам, а не по времени системы: если система держит
    аппаратные часы в местном времени, Recovery читает их как UTC, и время двух систем расходится
    на часовой пояс, а показание часов у обеих одно.
    """
    try:
        with open("/sys/class/rtc/rtc0/since_epoch", encoding="ascii") as file:
            return max(0, int(file.read().strip()))
    except (OSError, ValueError):
        return 0


def recovery_config(params, automatic=False, window=600):
    """Профиль хоста и открытая часть ключа оператора. Временный вход разрешает только BootNext;
    window - срок однократного входа (с), у задания он дольше: выключение системы бывает долгим."""
    cfg = dict(peer=params["peer"], port=params["port"], public_key_cert=params["public_key_cert"],
               password=params.get("password", ""), root=agent_root_info(), screen_port=params.get("screen_port", 5900))
    try:
        cfg["network"] = recovery_network(params["peer"])
    except OpError as error:
        if automatic:
            raise
        return cfg, "Настройте сеть через F2: " + str(error)
    net = cfg["network"]
    if automatic:
        cfg["expires"] = int(time.time()) + window
        cfg["rtc"] = rtc_seconds()
    return cfg, ("Ethernet: DHCP" if net["dhcp"] else
                 "Ethernet: %s/%s, шлюз %s" % (net["address"], net["prefix"], net["gateway"] or "-"))


def recovery_boot_entry(op, esp, entries):
    """Используем существующую запись. Новую ставим после всех прежних без изменения BootNext."""
    steps = []
    if entries:
        ref = entries[0]["num"]
        if not entries[0]["active"]:
            steps.append({"do": "active", "ref": ref, "active": True})
    else:
        ref = "recovery"
        steps.append({"do": "create", "device": esp["device"], "partuuid": esp["partuuid"],
                      "label": RECOVERY_LABEL, "file": RECOVERY_EFI, "ref": ref})
    order = efi_order()
    if ref not in order:
        steps.append({"do": "order", "order": order + [ref]})
    if steps:
        applied = efi_apply({"op": op, "steps": steps})
        ref = applied["keys"].get(ref, ref)
    return "DNO Recovery в меню загрузки UEFI, Boot" + ref


def recovery_esp():
    """Единственный подключённый системный ESP: (ответ efi_inspect, раздел, точка подключения)."""
    info = efi_inspect()
    if not info["writable"] or info["arch"] != "x86_64":
        raise OpError(info["reason"] or info["write_reason"] or "Требуется UEFI x86-64")
    candidates = [(part, path) for part in info["esps"] if part["esp"]
                  for path in part["mountpoints"] if path in ("/boot/efi", "/efi", "/boot") and os.path.ismount(path)]
    if len(candidates) != 1:
        raise OpError("Нужен один подключённый системный ESP (/boot/efi, /efi или /boot)")
    esp, top = candidates[0]
    if esp["fstype"] != "vfat":
        raise OpError("На %s нужна ФС FAT, обнаружена %s" % (esp["device"], esp["fstype"] or "неизвестная ФС"))
    if os.stat(top).st_dev != os.stat(esp["device"]).st_rdev:
        raise OpError("Точка подключения ESP изменилась, повторите проверку")
    return info, esp, top


def recovery(params):
    """Управление только собственным каталогом на смонтированном системном ESP."""
    action = params["action"]
    if action in ("kept", "clean"):
        return recovery_storage(params)
    info, esp, top = recovery_esp()
    folder = posixpath.join(top, "EFI/DNO")
    target = posixpath.join(folder, "recovery.efi")
    manifest = posixpath.join(folder, "recovery.json")
    config = posixpath.join(folder, RECOVERY_CONF)
    entries = [e for e in info["entries"] if e["device"] == esp["device"] and e["label"] == RECOVERY_LABEL
               and e["file"].lower() == RECOVERY_EFI.lower()]
    meta = read_json(manifest) or {}
    owned = meta.get("owner") == RECOVERY_OWNER
    secure = efi_var("SecureBoot")
    conflict = len(entries) > 1 or (not owned and (os.path.exists(folder) or entries))
    conflict_text = "Чужая папка EFI/DNO или неоднозначная запись UEFI"
    if action in ("status", "install", "boot_entry"):
        size = params.get("size", 0)
        free = shutil.disk_usage(top).free
        batch = params.get("esp_partuuid")
        if batch and esp["partuuid"] != batch:
            raise OpError("Раздел EFI изменился, повторите проверку")
        valid = (action != "install" and owned and os.path.isfile(target)
                 and recovery_digest(target) == meta.get("sha256"))
        matched = valid and meta["sha256"] == params.get("sha256")
        configured = False
        if matched:
            try:
                saved = read_recovery_conf(config)
                configured = (meta.get("config_version") == 1 and saved["public_key_cert"] == params.get("public_key_cert")
                              and saved["peer"] == params.get("peer") and saved["port"] == params.get("port")
                              and saved.get("password", "") == params.get("password", "")
                              and saved.get("screen_port", 5900) == params.get("screen_port", 5900))
            except OpError:
                pass
        current = configured and len(entries) == 1 and entries[0]["active"] and entries[0]["in_order"]
        boot_only = matched and not current
        reason = ""
        if conflict:
            reason = conflict_text
        elif action == "boot_entry" and (not matched or not batch):
            reason = "Образ Recovery изменился, повторите проверку"
        elif not current and os.statvfs(top).f_flag & os.ST_RDONLY:
            reason = "Раздел EFI подключён только для чтения"
        elif not matched and not 0 < size <= 1024 * MIB:
            reason = "Образ Recovery отсутствует или имеет неверный размер"
        elif not matched and free < recovery_required(size):
            reason = "На ESP не хватает места для нового образа и резерва 8 МиБ"
        # Для массовой установки нужен однозначный раздел и возможность автоматического входа.
        elif action == "status" or batch:
            if not esp["partuuid"]:
                reason = "У раздела EFI нет PARTUUID"
            elif secure != b"\0":
                reason = "Автоматический вход недоступен, Secure Boot включён или неизвестен"
        if action != "status" and reason:
            raise OpError(reason)
    if action == "boot_entry":
        cfg, note = recovery_config(params)
        write_recovery_conf(config, cfg)
        meta["config_version"] = 1
        write_json(manifest, meta)
        return {"notes": ["Обновлён recovery.conf", note, recovery_boot_entry(params["op"], esp, entries)]}
    if action == "status":
        check = dict(device=esp["device"], partuuid=esp["partuuid"], fstype=esp["fstype"], free=free,
                     required=0 if matched else recovery_required(size), current=current, boot_only=boot_only, reason=reason)
        return {"target": check, "notes": ["%s, FAT, свободно %d МиБ, Secure Boot: %s" % (
            esp["device"], free // MIB, {b"\1": "вкл", b"\0": "выкл"}.get(secure, "?")),
            "Recovery: %s, UEFI: %s" % ("SHA-256 совпадает" if valid else "нет проверенного образа",
                                       ", ".join("Boot" + e["num"] + (" (отключена)" if not e["active"] else
                                                 "" if e["in_order"] else " (вне меню)") for e in entries) or "нет записи")]}
    if conflict:
        raise OpError(conflict_text)
    if action == "install":
        cfg, note = recovery_config(params)
        if not owned:
            os.makedirs(folder)
            meta = {"owner": RECOVERY_OWNER}
            write_json(manifest, meta)
        staged = config + ".new"
        write_recovery_conf(staged, cfg)
        try:
            recovery_store(folder, params, sys.stdin.buffer)
            if os.path.isfile(config):
                os.replace(config, config + ".previous")
            elif os.path.isfile(config + ".previous"):
                os.unlink(config + ".previous")
            os.replace(staged, config)
        finally:
            if os.path.isfile(staged):
                os.unlink(staged)
        meta.update(previous=meta.get("sha256"), sha256=params["sha256"], config_version=1)
        write_json(manifest, meta)
        for legacy in ("network.json", "once.json"):
            path = posixpath.join(folder, legacy)
            if os.path.isfile(path):
                os.unlink(path)
        notes = ["Recovery записан, SHA-256: " + meta["sha256"], "Создан recovery.conf", note]
        if batch:
            notes.append(recovery_boot_entry(params["op"], esp, entries))
        elif not entries:
            efi_apply({"op": params["op"], "steps": [{"do": "create", "device": esp["device"],
                       "partuuid": esp["partuuid"], "label": RECOVERY_LABEL, "file": RECOVERY_EFI}]})
        return {"sha256": meta["sha256"], "notes": notes}
    if not owned:
        raise OpError("Recovery не установлен")
    if action == "remove":
        for entry in entries:
            efi_bootmgr(["-b", entry["num"], "-B"])
        for path in (config, config + ".previous", config + ".new", posixpath.join(folder, "once.json"),
                     posixpath.join(folder, "network.json"), target, target + ".previous", manifest) + tuple(
                         posixpath.join(folder, name) for name in JOB_FILES):
            if os.path.isfile(path):
                os.unlink(path)
        logs = posixpath.join(folder, RECOVERY_LOGS)
        if os.path.isdir(logs):
            shutil.rmtree(logs)
        if not os.listdir(folder):
            os.rmdir(folder)
        return {"notes": ["Recovery удалён"]}
    if action == "rollback":
        if not meta.get("previous") or recovery_digest(target + ".previous") != meta["previous"]:
            raise OpError("Нет проверенной предыдущей версии")
        os.replace(target + ".previous", target)
        if os.path.isfile(config + ".previous"):
            os.replace(config + ".previous", config)
        else:
            meta.pop("config_version", None)
            if os.path.isfile(config):
                os.unlink(config)
        meta.update(sha256=meta.pop("previous"))
        write_json(manifest, meta)
        return {"notes": ["Предыдущая версия восстановлена"]}
    if action in ("job_result", "job_clear", "logs"):
        return recovery_job_files(action, folder, params)
    if action in ("boot", "job"):
        return recovery_boot(action, params, info, folder, config, manifest, target, entries, meta, secure)
    raise OpError("Неизвестное действие Recovery")


# Файлы задания DNO Recovery в EFI/DNO: job.json - задание до загрузки Recovery, job.running.json - Recovery
# взял его (при загрузке, до выполнения: задание выполняется не больше одного раза), job.expired.json -
# Recovery загрузился позже срока и задание не выполнял, job.log - журнал хода, job.result.json - итог.
JOB_FILES = ("job.json", "job.running.json", "job.expired.json", "job.log", "job.result.json")
# Журналы сеансов Recovery на разделе EFI (каждая загрузка - файл): читается конец не больше LOG_READ_MAX.
RECOVERY_LOGS = "logs"
LOG_READ_MAX = 2 * MIB
JOB_MAX = 4 * MIB


def read_tail(path, limit=None):
    """Конец текстового файла не больше limit (LOG_READ_MAX) байт с начала строки; отрезанное начало - первой
    строкой."""
    limit = limit or LOG_READ_MAX
    size = os.path.getsize(path)
    with open(path, "rb") as handle:
        if size > limit:
            handle.seek(size - limit)
        data = handle.read(limit)
    if size <= limit:
        return data.decode("utf-8", "replace")
    cut = data.find(b"\n")
    if cut >= 0:
        data = data[cut + 1:]
    size_text = ("%.1f МиБ" % (size / MIB)).replace(".", ",") if size >= MIB else "%d КиБ" % max(1, size // 1024)
    return "... начало журнала не показано: файл %s, показан конец ...\n" % size_text + data.decode("utf-8", "replace")


def recovery_log_items(folder):
    """Журналы сеансов на разделе EFI, новые первыми: [{name, size, mtime}]."""
    logs = posixpath.join(folder, RECOVERY_LOGS)
    names = sorted((n for n in os.listdir(logs) if n.endswith(".log")), reverse=True) if os.path.isdir(logs) else []
    return [{"name": n, "size": os.path.getsize(posixpath.join(logs, n)),
             "mtime": int(os.path.getmtime(posixpath.join(logs, n)))} for n in names]


def recovery_job_files(action, folder, params):
    """Итог задания, его уборка и журналы сеансов Recovery на разделе EFI."""
    if action == "logs":
        items = recovery_log_items(folder)
        name = str(params.get("name") or "")
        if name:
            if name not in [item["name"] for item in items]:
                raise OpError("Нет журнала %s" % name)
            return {"name": name, "text": read_tail(posixpath.join(folder, RECOVERY_LOGS, name))}
        return {"items": items}
    job = str(params.get("job") or "")
    if not re.match(r"^[0-9A-Za-z_-]{1,64}$", job):
        raise OpError("Неверный номер задания")
    found = {}
    for name in JOB_FILES:
        path = posixpath.join(folder, name)
        if not os.path.isfile(path):
            continue
        if name == "job.log":
            with open(path, "rb") as handle:
                found[name] = handle.read(2 * MIB).decode("utf-8", "replace")
        else:
            found[name] = read_json(path) or {}
    ids = {str((found.get(n) or {}).get("id") or "") for n in JOB_FILES if n != "job.log" and n in found}
    ids.discard("")
    if ids and ids != {job}:
        # На разделе другое задание: его не трогаем.
        return {"job": job, "other": sorted(ids), "files": []}
    if action == "job_clear":
        for name in found:
            os.unlink(posixpath.join(folder, name))
        os.sync()
        return {"job": job, "removed": sorted(found)}
    return {"job": job, "files": sorted(found), "pending": "job.json" in found, "running": "job.running.json" in found,
            "expired": "job.expired.json" in found, "result": found.get("job.result.json"),
            "log": found.get("job.log", "")}


# Очистка: журналы прошлых сеансов, предыдущая версия Recovery и копии настроек GRUB. Файлы задания (JOB_FILES)
# сюда не входят: это его состояние, их убирает ядро, когда забрало итог.


def recovery_previous(folder):
    """Файлы предыдущей версии Recovery (образ и настройки), которые есть на разделе EFI."""
    paths = [posixpath.join(folder, name + ".previous") for name in ("recovery.efi", RECOVERY_CONF)]
    return [path for path in paths if os.path.isfile(path)]


def recovery_kept(folder):
    """Что Recovery хранит на разделе EFI: {logs, previous: {id, size} или None}. Номер предыдущей версии меняется
    вместе с ней: удаляется только та, которую видел пользователь."""
    meta = read_json(posixpath.join(folder, "recovery.json")) or {}
    size = sum(os.path.getsize(path) for path in recovery_previous(folder))
    return {"logs": recovery_log_items(folder), "previous": {
        "id": "%s-%d" % (str(meta.get("previous") or "")[:16], size), "size": size} if size else None}


def recovery_drop(folder, logs, previous, current, removed):
    """Удалить журналы сеансов по именам и предыдущую версию по номеру; удалённое - в removed. Чего уже нет -
    не ошибка. current - журнал идущего сеанса: в него ещё пишет Recovery."""
    kept = recovery_kept(folder)
    if current and current in logs:
        raise OpError("Журнал этого сеанса Recovery ещё пишется, удалить его нельзя")
    if previous and kept["previous"]:
        if kept["previous"]["id"] != previous:
            raise OpError("Предыдущая версия Recovery сменилась: перечитайте список")
        # Сначала отметка: после сбоя питания откат не возьмёт версию, удалённую наполовину.
        manifest = posixpath.join(folder, "recovery.json")
        meta = read_json(manifest) or {}
        if "previous" in meta:
            meta.pop("previous")
            write_json(manifest, meta)
            os.sync()
        for path in recovery_previous(folder):
            os.unlink(path)
        removed["previous"] = True
    for item in kept["logs"]:
        if item["name"] in logs:
            os.unlink(posixpath.join(folder, RECOVERY_LOGS, item["name"]))
            removed["logs"].append(item["name"])
    os.sync()


def storage_reply(params, esp, systems, current=""):
    """Список (action kept) или удаление выбранного и новый список (clean) - общая часть системы и Recovery.

    esp(work, write) вызывает work(папка EFI/DNO), systems - [{system, name, open}], где open(work, write) вызывает
    work(каталог GRUB). Раздел EFI и системы независимы: сбой одного (esp_reason, grub_reason, errors) не мешает
    остальным, и removed называет только то, что удалено на самом деле."""
    failures = (OpError, OSError, ValueError)
    reply = {"logs": [], "previous": None, "grub": [], "esp_reason": "", "grub_reason": ""}
    if params["action"] == "clean":
        removed, errors = {"logs": [], "previous": False, "grub": []}, []
        logs, previous = list(params.get("logs") or []), str(params.get("previous") or "")
        if logs or previous:
            try:
                esp(lambda folder: recovery_drop(folder, logs, previous, current, removed), True)
            except failures as error:
                errors.append(str(error))
        groups = {}
        for item in params.get("grub") or []:
            groups.setdefault(item["system"], []).append(item["id"])
        for key, ids in groups.items():
            place = next((item for item in systems if item["system"] == key), None)
            done = []
            try:
                if place is None:
                    raise OpError("Система с копиями настроек GRUB не найдена: перечитайте список")
                place["open"](lambda folder, ids=ids, done=done: grub_drop(folder, ids, done), True)
            except failures as error:
                errors.append(str(error))
            removed["grub"] += [{"system": key, "id": name} for name in done]
        reply.update(removed=removed, errors=errors)
    try:
        reply.update(esp(recovery_kept, False))
    except failures as error:
        reply["esp_reason"] = str(error)
    for place in systems:
        try:
            copies = place["open"](lambda folder: grub_copies(folder, partial=True), False)
            reply["grub"] += [dict(copy, system=place["system"], name=place["name"]) for copy in copies]
        except failures as error:
            reply["grub_reason"] = str(error)
    return reply


def recovery_storage(params):
    """Хранимое Recovery на хосте в системе. Копии GRUB видны и там, где Recovery на разделе EFI не установлен
    (настройки меняли с флешки)."""
    folder, reason = "", ""
    try:
        folder = posixpath.join(recovery_esp()[2], "EFI/DNO")
        if (read_json(posixpath.join(folder, "recovery.json")) or {}).get("owner") != RECOVERY_OWNER:
            folder, reason = "", "Recovery не установлен"
    except OpError as error:
        reason = str(error)

    def esp(work, _write):
        if not folder:
            raise OpError(reason)
        return work(folder)

    systems = [{"system": "", "name": "", "open": lambda work, _write: work(grub_paths("/")[0])}]
    if params["action"] != "clean":
        return storage_reply(params, esp, systems)
    # Замок хоста: в это время не начнутся клонирование, правка разделов и операция снимков.
    lease(params["op"], 300)
    try:
        return storage_reply(params, esp, systems)
    finally:
        unlease(params["op"])


def recovery_boot(action, params, info, folder, config, manifest, target, entries, meta, secure):
    """Однократный вход в Recovery по BootNext: сеанс оператора (boot) или задание (job)."""
    if action in ("boot", "job"):
        if not entries or not entries[0]["active"] or recovery_digest(target) != meta.get("sha256"):
            raise OpError("Нет активной записи или повреждён образ Recovery")
        if info["next"]:
            raise OpError("Уже назначена следующая загрузка Boot" + info["next"])
        if secure != b"\0":
            raise OpError("Сначала проверьте доверие к подписи при локальной загрузке с Secure Boot")
        if meta.get("config_version") != 1:
            raise OpError("Обновите установленный образ DNO Recovery перед перезагрузкой")
        saved = read_recovery_conf(config)
        if saved["public_key_cert"] != params["public_key_cert"]:
            raise OpError("Другой ключ ядра. Обновите настройки через массовую установку Recovery")
        job_path = posixpath.join(folder, "job.json")
        job = None
        if action == "job":
            job = params.get("job")
            if not isinstance(job, dict) or not re.match(r"^[0-9A-Za-z_-]{1,64}$", str(job.get("id") or "")):
                raise OpError("Неверное задание")
            if meta.get("sha256") != params.get("sha256"):
                raise OpError("Обновите DNO Recovery на хосте: установленный образ не умеет выполнять задания")
            # Мешает только задание, итога которого ещё нет: ждёт Recovery (job.json) или прервано
            # (job.running.json без job.result.json), ядро заберёт его итог, когда хост будет в системе.
            finished = os.path.isfile(posixpath.join(folder, "job.result.json"))
            busy = [name for name in ("job.json", "job.running.json") if os.path.isfile(posixpath.join(folder, name))
                    and (read_json(posixpath.join(folder, name)) or {}).get("id") != job["id"]
                    and not (name == "job.running.json" and finished)]
            if busy:
                raise OpError("На хосте уже есть задание DNO Recovery (%s): дождитесь его итога" % ", ".join(busy))
            data = json.dumps(dict(job, system_boot=info.get("current") or ""), ensure_ascii=False).encode("utf-8")
            if len(data) > JOB_MAX:
                raise OpError("Задание слишком большое")
            if shutil.disk_usage(posixpath.dirname(job_path)).free < len(data) + MIB:
                raise OpError("На разделе EFI нет места для задания")
            for name in JOB_FILES:
                path = posixpath.join(folder, name)
                if os.path.isfile(path):
                    os.unlink(path)
            tmp = job_path + ".tmp"
            with open(tmp, "wb") as handle:
                handle.write(data)
                handle.flush()
                os.fsync(handle.fileno())
            os.replace(tmp, job_path)
        cfg, _ = recovery_config(params, automatic=True, window=1800 if job else 600)
        cfg["mode"] = "job" if job else "operator"
        if job:
            cfg["job"] = job["id"]
        write_recovery_conf(config, cfg)
        os.sync()
        try:
            efi_bootmgr(["-n", entries[0]["num"]])
            if efi_u16(efi_var("BootNext")) != int(entries[0]["num"], 16):
                raise OpError("Прошивка не приняла BootNext")
            reboot_host()
        except Exception:
            for key in ("expires", "rtc", "mode", "job"):
                saved.pop(key, None)
            write_recovery_conf(config, saved)
            if job and os.path.isfile(job_path):
                os.unlink(job_path)
            if efi_u16(efi_var("BootNext")) == int(entries[0]["num"], 16):
                efi_bootmgr(["-N"])
            raise
        return {"network": cfg["network"], "boot_id": boot_id(), "machine_id": read_text("/etc/machine-id").strip(),
                "system_boot": info.get("current") or "", "identity": host_identity()}
    raise OpError("Неизвестное действие Recovery")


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
        if command == "screen-on" and len(argv) == 2:
            return reply(screen_on(decode_arg(argv[1])))
        if command == "screen-off" and len(argv) == 2:
            return reply(screen_off(decode_arg(argv[1])))
        if command == "reboot" and len(argv) == 1:
            return reply(reboot_host())
        if command == "boot-id" and len(argv) == 1:
            return reply({"boot_id": boot_id()})
        if command == "part-apply" and len(argv) == 2:
            return reply(part_apply(decode_arg(argv[1])))
        if command == "part-mount" and len(argv) == 2:
            return reply(part_mount(decode_arg(argv[1])))
        if command == "part-unmount" and len(argv) == 2:
            return reply(part_unmount(decode_arg(argv[1])))
        if command == "efi-inspect" and len(argv) == 1:
            return reply(efi_inspect())
        if command == "efi-apply" and len(argv) == 2:
            return reply(efi_apply(decode_arg(argv[1])))
        if command == "recovery" and len(argv) == 2:
            return reply(recovery(decode_arg(argv[1])))
        if command == "agent-support" and len(argv) == 2:
            return reply(agent_support(decode_arg(argv[1])))
        if command == "agent-prepare" and len(argv) == 2:
            return reply(agent_prepare(decode_arg(argv[1])))
        if command == "agent-enter" and len(argv) == 2:
            return reply(agent_enter(decode_arg(argv[1])))
        if command == "agent-status" and len(argv) == 1:
            return reply(agent_status())
        if command == "agent-leave" and len(argv) == 1:
            return reply(agent_leave())
        if command == "agent-cleanup" and len(argv) == 2:
            return reply(agent_cleanup(decode_arg(argv[1])))
        if command == "install-support" and len(argv) == 2:
            return reply(install_support(decode_arg(argv[1])))
        if command == "install-write" and len(argv) == 2:
            return reply(install_write(decode_arg(argv[1])))
        if command == "install-boot" and len(argv) == 2:
            return reply(install_boot(decode_arg(argv[1])))
        if command == "install-images" and len(argv) == 2:
            return reply(install_images(decode_arg(argv[1])))
        if command == "install-cleanup" and len(argv) == 2:
            return reply(install_cleanup(decode_arg(argv[1])))
        return reply({"error": "Неизвестная команда"}, 2)
    except (OpError, KeyError) as error:
        text = str(error) if isinstance(error, OpError) else "Не хватает параметра %s" % error
        if streaming:
            emit(ERROR_MARK, text)
            return 1
        screen_write("Ошибка: " + text)
        return reply({"error": text}, 1)
    except Exception as error:  # noqa: BLE001 - причина уходит ядру одной строкой
        text = "%s: %s" % (type(error).__name__, error)
        if streaming:
            emit(ERROR_MARK, text)
            return 1
        screen_write("Ошибка: " + text)
        return reply({"error": text}, 1)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:], globals().get("SOURCE", "")))
