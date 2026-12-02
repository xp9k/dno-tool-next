"""Сведения о хосте для подписей и подсказок списка и строки пользователя окна VNC.

Одна короткая SSH-команда (скрипт с тегами) собирает все поля; результат хранится
в кэше со сроком жизни. Сбор запускает каждый пинг «в сети» при настройке
«Запрашивать сведения при пинге» (решение ядра, а не окна); хосты не в сети не
опрашиваются, у ушедшего из сети хоста сведения сбрасываются. Окно VNC запрашивает
сведения без проверки статуса (`force`). Итог - событие `host_info.updated`.
"""

from __future__ import annotations

import logging
import re
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from typing import Any, Callable, Dict, List

from core.commands.device import Device
from core.services.pools import TrackedThreadPoolExecutor

log = logging.getLogger(__name__)

UPDATED_EVENT = "host_info.updated"

# TTL кэша данных хоста (секунды). По истечении - повторный запрос при наведении.
INFO_TTL_SEC = 60

# iid локальной ноды (дублирует device_tree.LOCAL_NODE_IID: импорт UI-модуля
# из сервиса недопустим - Qt-цикл импортов).
_LOCAL_NODE_IID = "local"

# Живые поля (сбор по SSH). Порядок - порядок в подсказке.
LIVE_FIELDS = (
    "user", "user_full", "hostname", "login_time", "uptime", "boot_time",
    "os", "load", "memory", "sessions", "vnc", "recording",
)
# Живые поля подсказки по умолчанию (пока клиент не сообщил свой выбор).
DEFAULT_TOOLTIP_FIELDS = ("user", "login_time", "uptime", "vnc")


@dataclass
class HostInfoSnapshot:
    """Данные хоста, собранные одной SSH-командой."""

    user: str = ""
    user_full: str = ""  # GECOS (поле 5 passwd до запятой) для user
    hostname: str = ""  # вывод hostname на хосте (может отличаться от имени в списке)
    login_time: str = ""
    uptime: str = ""
    boot_time: str = ""
    os: str = ""
    load: str = ""
    memory: str = ""
    sessions: str = ""
    vnc: str = ""
    # Идущие на хосте удалённая запись и трансляция («идёт запись»); пусто - нет.
    recording: str = ""
    fetched_at: float = 0.0

    def to_dict(self) -> dict:
        """Поля для API: живые поля и время сбора."""
        return {**{key: self.field(key) for key in LIVE_FIELDS}, "fetched_at": self.fetched_at}

    def field(self, key: str) -> str:
        return getattr(self, key, "") or ""

    def is_expired(self, max_age: float | None = None) -> bool:
        limit = INFO_TTL_SEC if max_age is None else max_age
        return (time.time() - self.fetched_at) > limit


def snapshot_from_fields(fields: dict) -> HostInfoSnapshot:
    """dict полей -> HostInfoSnapshot; ключи вне LIVE_FIELDS игнорируются."""
    snap = HostInfoSnapshot(fetched_at=time.time())
    for key, value in (fields or {}).items():
        if key in LIVE_FIELDS:
            setattr(snap, key, "" if value is None else str(value))
    return snap


# Batch-скрипт: один SSH-вызов собирает все поля. Каждая строка данных
# помечена тегом "DNO|TAG|" и валидируется по типу при парсинге - смешивание
# полей (сдвиг позиционных блоков, пустые блоки, эхо/промпт PTY) невозможно.
# PTY SSHWorker эхом повторяет команду и промпт - такие строки не содержат
# тега и отбрасываются автоматически.
_DNO_TAG = "DNO|"

# Каждое поле - отдельный echo с тегом; тег всегда в НАЧАЛЕ строки вывода.
# PTY-эхо команды начинается с промпта (тег не в начале строки) -> отсекается.
# Перенос длинного эха по ширине терминала (PTY default 80 колонок) может
# уронить продолжение на начало строки, поэтому литерал тега в команде
# отсутствует: он собирается shell-переменной $D (эхо печатает '$D|WHO|...' -
# строка никогда не начинается с 'DNO|').
_HOST_INFO_SCRIPT = (
    "D=DNO; "
    "echo \"$D|WHO|$(who 2>/dev/null | head -20 | tr '\\n' '~')\"; "
    'echo "$D|UPT|$(cat /proc/uptime 2>/dev/null)"; '
    'echo "$D|BOOT|$(uptime -s 2>/dev/null)"; '
    'echo "$D|OS|$(. /etc/os-release 2>/dev/null && echo "$PRETTY_NAME")"; '
    'echo "$D|HOSTNAME|$(hostname 2>/dev/null || cat /etc/hostname 2>/dev/null)"; '
    'echo "$D|LOAD|$(cat /proc/loadavg 2>/dev/null)"; '
    "echo \"$D|MEM|$(free -m 2>/dev/null | awk '/^Mem:/{print $2, $3}')\"; "
    # VNC-сервер: тот же порядок, что у KRFBService._host_server - включённая
    # служба kmsvnc, затем x11vnc, затем KRFB (служба мастера krfb-dno или
    # процесс krfb; бинарник KRFB есть в МОС всегда и признаком не считается).
    # Строка: «имя состояние [версия]», без сервера - «none».
    "V=; for s in kmsvnc x11vnc; do "
    '[ "$(systemctl is-enabled $s.service 2>/dev/null)" = enabled ] && '
    '{ V="$s $(systemctl is-active $s.service 2>/dev/null) '
    "$(rpm -q --qf '%{VERSION}-%{RELEASE}' $s 2>/dev/null | grep -E '^[0-9]')\"; break; }; "
    "done; "
    'if [ -z "$V" ]; then K=; '
    "systemctl --global is-enabled krfb-dno.service 2>/dev/null | grep -qx enabled && K=1; "
    "ls /home/*/.config/systemd/user/*.wants/krfb-dno.service >/dev/null 2>&1 && K=1; "
    "if pgrep -x krfb >/dev/null 2>&1; then V='krfb active'; "
    "elif [ -n \"$K\" ]; then V='krfb inactive'; fi; fi; "
    'echo "$D|VNC|${V:-none}"; '
    # Полные имена (GECOS до первой запятой) всех вошедших: «логин:имя~...»;
    # нужный логин выбирает разбор (_pick_user_session).
    "echo \"$D|GECOS|$(for u in $(who 2>/dev/null | awk '{print $1}' | sort -u); do "
    "printf '%s:%s~' \"$u\" \"$(getent passwd \"$u\" 2>/dev/null | cut -d: -f5 | cut -d, -f1)\"; "
    'done)"; '
    # Удалённая запись и трансляция, оставленные работать на хосте: каталоги
    # сессий пользователя входа (hosts/recording/remote_runtime.py) без итога,
    # чей супервизор жив. Строка «записей трансляций».
    "R=0; S=0; for d in \"$HOME\"/.local/state/dno-tool/recordings/*/; do "
    '[ -f "$d/config.json" ] && [ ! -f "$d/result.json" ] && [ -f "$d/supervisor.json" ] || continue; '
    "p=$(sed -n 's/.*\"pid\": *\\([0-9][0-9]*\\).*/\\1/p' \"$d/supervisor.json\"); "
    '[ -n "$p" ] && [ -d "/proc/$p" ] || continue; '
    "if grep -q '\"mode\": *\"record\"' \"$d/meta.json\" 2>/dev/null; then R=$((R+1)); else S=$((S+1)); fi; "
    'done; echo "$D|REC|$R $S"'
)


def _format_uptime(seconds: float) -> str:
    """Секунды -> 'N д N ч N мин' (компактно, без нулевых компонентов)."""
    try:
        total = int(float(seconds))
    except (TypeError, ValueError):
        return ""
    if total < 0:
        return ""
    days, rem = divmod(total, 86400)
    hours, rem = divmod(rem, 3600)
    minutes = rem // 60
    parts = []
    if days:
        parts.append(f"{days} д")
    if hours:
        parts.append(f"{hours} ч")
    parts.append(f"{minutes} мин")
    return " ".join(parts)


# Удалённый сеанс who: псевдотерминал и адрес в скобках, не номер дисплея
# («root pts/0 2026-11-11 10:00 (192.168.1.5)»). Сюда же попадает сеанс самого
# опроса: SSHWorker запрашивает PTY, и sshd пишет его в utmp.
_REMOTE_SESSION_RE = re.compile(r"^\S+\s+pts/\S+.*\((?!:)[^)]*\)\s*$")


def _pick_user_session(sessions: List[str]) -> str:
    """Сеанс для поля «Текущий пользователь»: первый локальный (графический
    или консольный); только сеансы по SSH - пусто (за компьютером никого).

    Сеанс самого опроса всегда есть в who (SSHWorker с PTY), поэтому
    вход по SSH пользователем за компьютером не считается: иначе у хоста
    без входа показывался бы логин учётных данных опроса (проверено на МОС).
    """
    for line in sessions:
        if not _REMOTE_SESSION_RE.match(line):
            return line
    return ""


_HAS_TAG_RE = re.compile(r"^\s*DNO\|[A-Z]+\|", re.MULTILINE)


def _parse_host_info_script(output: str) -> HostInfoSnapshot:
    """Разобрать tagged-вывод batch-скрипта.

    Каждая строка данных имеет вид ``DNO|TAG|значение`` - парсится строго
    по тегу, позиционные предположения отсутствуют. Эхо команды и промпт
    шелла (PTY) не содержат тега и игнорируются. Повторные строки с тем же
    тегом игнорируются (берётся первая). Смешивание полей невозможно.
    """
    snap = HostInfoSnapshot(fetched_at=time.time())
    seen = set()
    gecos: Dict[str, str] = {}
    # Тег обязан быть в НАЧАЛЕ строки - эхо команды (промпт + весь скрипт)
    # не начинается с тега и отсекается этим условием.
    tag_re = re.compile(r"^DNO\|([A-Z]+)\|(.*)")

    for raw_line in output.splitlines():
        line = raw_line.strip()
        m = tag_re.match(line)
        if not m:
            continue  # эхо команды / промпт / служебный вывод
        tag, payload = m.group(1), m.group(2).strip()
        if tag in seen:
            continue
        seen.add(tag)

        if tag == "WHO":
            # payload: строки сеансов, склеенные '~' (tr '\n' '~').
            # Эхо-фрагменты (содержат 'who |' или 'head -') отбрасываем.
            sessions = [
                s.strip()
                for s in payload.split("~")
                if s.strip() and "who" not in s and "head" not in s
            ]
            if sessions:
                parts = _pick_user_session(sessions).split()
                if parts:
                    snap.user = parts[0]
                if len(parts) >= 4:
                    if re.match(r"^\d{4}-\d{2}-\d{2}$", parts[2]):
                        snap.login_time = _format_login_time_iso(parts[2], parts[3])
                    elif len(parts) >= 5 and re.match(r"^\w{3}$", parts[2]):
                        snap.login_time = f"{parts[3]} {parts[2]} {parts[4]}"
                snap.sessions = str(len(sessions))
        elif tag == "UPT":
            nums = payload.split()
            if nums:
                snap.uptime = _format_uptime(nums[0])
        elif tag == "BOOT":
            snap.boot_time = _format_boot_time(payload)
        elif tag == "OS":
            snap.os = payload.strip().strip('"')
        elif tag == "HOSTNAME":
            name = payload.strip()
            # Имя узла без пробелов; эхо и мусор PTY отбрасываются.
            if name and " " not in name and len(name) <= 253:
                snap.hostname = name
        elif tag == "LOAD":
            load_parts = payload.split()
            if len(load_parts) >= 3:
                snap.load = f"{load_parts[0]} / {load_parts[1]} / {load_parts[2]}"
        elif tag == "MEM":
            mem_parts = payload.split()
            if len(mem_parts) >= 2:
                try:
                    total_mb = int(mem_parts[0])
                    used_mb = int(mem_parts[1])
                    if total_mb > 0:
                        snap.memory = f"{used_mb} / {total_mb} МБ"
                except ValueError:
                    pass
        elif tag == "VNC":
            snap.vnc = _format_vnc(payload)
        elif tag == "GECOS":
            gecos = _parse_gecos(payload)
        elif tag == "REC":
            snap.recording = format_recording(payload)

    if snap.user:
        snap.user_full = gecos.get(snap.user, "")
    return snap


def format_recording(payload: str) -> str:
    """'1 0' (записей, трансляций) -> 'идёт запись'; нет сессий или мусор -> пусто."""
    parts = (payload or "").split()
    if len(parts) != 2 or not all(part.isdigit() for part in parts):
        return ""
    records, streams = int(parts[0]), int(parts[1])
    names = []
    if records:
        names.append("запись" if records == 1 else f"запись ({records})")
    if streams:
        names.append("трансляция" if streams == 1 else f"трансляция ({streams})")
    if not names:
        return ""
    return ("идёт " if len(names) == 1 else "идут ") + " и ".join(names)


# Имя учётной записи Linux: отсекает эхо команды и мусор PTY в записях GECOS.
_LOGIN_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_.-]*\$?$")


def _parse_gecos(payload: str) -> Dict[str, str]:
    """«логин:полное имя~...» -> {логин: полное имя}; пустые имена пропускаются."""
    result: Dict[str, str] = {}
    for entry in (payload or "").split("~"):
        login, sep, full = entry.partition(":")
        login, full = login.strip(), full.strip()
        if sep and full and _LOGIN_RE.match(login) and login not in result:
            result[login] = full
    return result


# Состояние службы (systemctl is-active) -> текст подсказки.
_VNC_STATES = {
    "active": "работает",
    "inactive": "остановлен",
    "failed": "ошибка запуска",
    "activating": "запускается",
    "deactivating": "останавливается",
}
_VNC_NAMES = {"kmsvnc": "kmsvnc", "x11vnc": "x11vnc", "krfb": "KRFB"}


def _format_vnc(payload: str) -> str:
    """'kmsvnc active 0.0.6-11.2024…dno' -> 'kmsvnc 0.0.6-11, работает'.

    'none' -> 'не найден'. Незнакомый вывод (эхо, мусор) -> пусто: поле не
    показывается, а не показывает неверное.
    """
    parts = (payload or "").split()
    if parts == ["none"]:
        return "не найден"
    if len(parts) < 2 or parts[0] not in _VNC_NAMES:
        return ""
    name = _VNC_NAMES[parts[0]]
    if len(parts) >= 3 and re.match(r"^\d[\w.+~-]*$", parts[2]):
        # VERSION-RELEASE без даты и коммита (как short_evr мастера): 0.0.6-11.
        version, _, release = parts[2].partition("-")
        build = release.split(".", 1)[0]
        name = f"{name} {version}-{build}" if build else f"{name} {version}"
    state = _VNC_STATES.get(parts[1])
    if state is None and re.match(r"^[a-z-]+$", parts[1]):
        state = parts[1]
    return f"{name}, {state}" if state else name


def _format_login_time_iso(day: str, time_str: str) -> str:
    """('2026-09-03', '10:24') -> '03.09 10:24' - компактный формат."""
    m = re.match(r"^(\d{4})-(\d{2})-(\d{2})$", day or "")
    if m:
        return f"{m.group(3)}.{m.group(2)} {time_str}"
    return f"{day} {time_str}".strip()


def _format_boot_time(value: str) -> str:
    """'2026-09-03 08:15:00' -> '03.09.2026 08:15' (без секунд); не-ISO - как есть."""
    m = re.match(r"^(\d{4})-(\d{2})-(\d{2})\s+(\d{2}:\d{2})", (value or "").strip())
    if m:
        year, month, day, hm = m.groups()
        return f"{day}.{month}.{year} {hm}"
    return (value or "").strip()


class HostInfoService:
    """Кэш сведений (срок, защита от повторных запросов) и фоновый сбор по SSH."""

    def __init__(self, publish: Callable[[str, dict], Any], hosts: Callable[[str], dict],
                 online: Callable[[str], bool | None], threads: Callable[[], int],
                 fields: Callable[[], list[str]] | None = None) -> None:
        self._publish = publish
        # Поля подсказки выбирают программы (их параметр), ядро знает их по подпискам; без подписок - по умолчанию.
        self._fields = fields
        self._hosts = hosts
        self._online = online
        self._threads = threads
        self._cache: Dict[str, HostInfoSnapshot] = {}
        self._in_flight: set[str] = set()
        # Последняя записанная в журнал ошибка хоста: сбор идёт на каждый пинг, одна и та же причина не повторяется.
        self._logged_errors: dict[str, str] = {}
        self._lock = threading.Lock()
        self._pool: ThreadPoolExecutor | None = None
        self._pool_size = 0
        self._stopped = False

    # --- Поля подсказки ------------------------------------------------------------

    def enabled_fields(self) -> list[str]:
        """Живые поля подсказки: выбор подписанных программ (порядок выбора), без выбора - по умолчанию."""
        chosen = self._fields() if self._fields is not None else []
        live = list(dict.fromkeys(key for key in chosen if key in LIVE_FIELDS))
        return live or list(DEFAULT_TOOLTIP_FIELDS)

    def snapshot(self) -> dict[str, Any]:
        """Кэш целиком и хосты, по которым идёт сбор."""
        with self._lock:
            return {
                "items": {iid: snap.to_dict() for iid, snap in self._cache.items()},
                "fetching": sorted(self._in_flight),
            }

    def get(self, iid: str) -> HostInfoSnapshot | None:
        with self._lock:
            return self._cache.get(iid)

    def invalidate(self, iid: str) -> None:
        """Хост ушёл из сети: прежний пользователь больше не верен."""
        with self._lock:
            dropped = self._cache.pop(iid, None) is not None
        if dropped:
            self._publish(UPDATED_EVENT, {"iid": iid, "fetching": False, "info": None, "error": ""})

    def clear(self) -> None:
        with self._lock:
            iids = list(self._cache)
            self._cache.clear()
        for iid in iids:
            self._publish(UPDATED_EVENT, {"iid": iid, "fetching": False, "info": None, "error": ""})

    def request(self, iid: str, *, max_age: float | None = None, force: bool = False) -> bool:
        """Запустить сбор; False - свежий кэш, сбор уже идёт или хост не в сети.

        force - без проверки статуса (окно VNC: хост может не пинговаться списком).
        """
        if not force and self._online(iid) is not True:
            return False
        try:
            host = self._hosts(iid)
        except Exception:  # noqa: BLE001 - хоста нет в списке
            return False
        with self._lock:
            if self._stopped:
                return False
            cached = self._cache.get(iid)
            if cached is not None and not cached.is_expired(max_age):
                return False
            if iid in self._in_flight:
                return False
            self._in_flight.add(iid)
            pool = self._executor()
        if cached is None:
            # Данных ещё нет: подпись и подсказка показывают, что сбор идёт.
            self._publish(UPDATED_EVENT, {"iid": iid, "fetching": True, "info": None, "error": ""})
        try:
            device = Device.from_host(host)
            pool.submit(self._fetch, iid, device,
                        metadata={"type": "host_info", "host": device.host, "device": device.name})
        except RuntimeError:
            with self._lock:
                self._in_flight.discard(iid)
            return False
        return True

    def begin_external(self, iid: str, *, max_age: float | None = None, force: bool = False) -> bool:
        """Сбор сведений вне службы (хост удалённой ноды): False - свежий кэш или сбор уже идёт."""
        with self._lock:
            if self._stopped or iid in self._in_flight:
                return False
            cached = self._cache.get(iid)
            if cached is not None and not force and not cached.is_expired(max_age):
                return False
            self._in_flight.add(iid)
        if cached is None:
            self._publish(UPDATED_EVENT, {"iid": iid, "fetching": True, "info": None, "error": ""})
        return True

    def finish_external(self, iid: str, fields: dict[str, Any] | None, error: str) -> None:
        """Итог сбора вне службы: поля ответа ноды или причина отказа."""
        with self._lock:
            self._in_flight.discard(iid)
            if fields is not None and not self._stopped:
                self._cache[iid] = snapshot_from_fields(fields)
            elif fields is None:
                self._cache.pop(iid, None)
            current = self._cache.get(iid)
            stopped = self._stopped
        if not stopped:
            self._publish(UPDATED_EVENT, {"iid": iid, "fetching": False,
                                          "info": current.to_dict() if current is not None else None,
                                          "error": error})

    def stop(self) -> None:
        with self._lock:
            self._stopped = True
            pool, self._pool = self._pool, None
        if pool is not None:
            pool.shutdown(wait=False, cancel_futures=True)

    def _executor(self) -> ThreadPoolExecutor:
        """Пул на `network.thread_count` потоков (меняется вместе с настройкой)."""
        size = max(1, int(self._threads()))
        if self._pool is None or size != self._pool_size:
            if self._pool is not None:
                self._pool.shutdown(wait=False)
            self._pool = TrackedThreadPoolExecutor(max_workers=size, thread_name_prefix="host-info", label="Сведения о хостах")
            self._pool_size = size
        return self._pool

    def _fetch(self, iid: str, device: Device) -> None:
        from core.commands.ssh import SSHWorker

        error = ""
        snap: HostInfoSnapshot | None = None
        try:
            output, ok = SSHWorker().execute(device, _HOST_INFO_SCRIPT, timeout=10)
            if not ok and not output.strip():
                raise RuntimeError(output or "SSH failed")
            # Ненулевой код (например, нет free) данные не портит, но без единой строки
            # с тегом это не сведения, а текст отказа (аутентификация, sudo, таймаут):
            # пустой снимок показал бы «нет входа» у каждого хоста.
            if not _HAS_TAG_RE.search(output):
                raise RuntimeError(output.strip() or "SSH failed")
            snap = _parse_host_info_script(output)
            snap.fetched_at = time.time()
        except Exception as exc:  # noqa: BLE001 - причина уходит в событие и журнал
            error = str(exc) or type(exc).__name__
            # Ошибка контекста runtime - сбой самой службы, а не хоста: без трассировки поток-источник не найти.
            from core.context import NoContextError

            with self._lock:
                repeated = self._logged_errors.get(iid) == error
                self._logged_errors[iid] = error
            if repeated:
                log.debug("Сведения о хосте %s не получены: %s", device.host, error)
            else:
                log.warning("Сведения о хосте %s не получены: %s", device.host, error,
                            exc_info=isinstance(exc, NoContextError))
        with self._lock:
            if snap is not None:
                self._logged_errors.pop(iid, None)
            self._in_flight.discard(iid)
            if snap is not None and not self._stopped:
                self._cache[iid] = snap
            current = self._cache.get(iid)
            stopped = self._stopped
        if not stopped:
            self._publish(UPDATED_EVENT, {"iid": iid, "fetching": False,
                                          "info": current.to_dict() if current is not None else None,
                                          "error": error})
