"""Параметры ядра: разделы, которые правит клиент.

Каждый раздел верхнего уровня (ssh, network, display, web, nodes, camera, ...) - раздел файла
config.conf (core/storage/configfile.py). Изменение - чтение разделов, правка известных
ключей, запись только изменённых разделов (вместе со связанными таблицами в одной транзакции). Неизвестные
разделы и поля сохраняются как есть. Учётные данные - не параметры: они в своих
таблицах (core/storage/credentials.py). Списки окон пингера, сканера и карты сети - тоже
записи: таблицы core/storage/lists.py, их читают и пишут методы этих окон здесь.
"""

from __future__ import annotations

import copy
import logging
import math
import threading
from collections.abc import Callable
from dataclasses import asdict
from typing import Any

from core import logging_setup, secrets
from core.errors import Invalid, StorageError
from core.storage.db import Database
from core.storage.secret_fields import VNC_PASSWORD, reveal_vnc_password
from core.thumbnails.config import load_thumbnail_config, merge_thumbnail_settings

log = logging.getLogger(__name__)

PASSWORD_UNCHANGED = secrets.SECRET_MASK
THREAD_COUNT_RANGE = (1, 64)
# Способ связи с Veyon Server хостов (`core/veyon/service.py`).
VEYON_TRANSPORTS = ("native", "webapi", "cli")

# Значения по умолчанию отсутствующих ключей.
DEFAULTS: dict[str, Any] = {
    "ssh": {
        "port": 22,
        "strict_host_checking": False,
        "command_timeout": 30,
        "connect_timeout": 5,
        "locale": "ru_RU.UTF-8",
    },
    "network": {"thread_count": 8, "ping_interval": 30, "ping_timeout": 2.0},
    "execution": {"thread_count": 8},
    # Журнал ядра (core/logging_setup.py): уровень файла core.log, уровень stderr (у службы - journald),
    # сколько одинаковых записей пропускается за минуту (0 - без ограничения).
    "log": {"level": logging_setup.DEFAULT_LEVEL, "journal_level": logging_setup.DEFAULT_JOURNAL_LEVEL,
            "repeat_limit": logging_setup.DEFAULT_REPEAT_LIMIT},
}


def _int(value: Any, low: int, high: int, name: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int) or not low <= value <= high:
        raise Invalid(f"{name}: ожидается целое {low}..{high}")
    return value


def _float(value: Any, low: float, high: float, name: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        raise Invalid(f"{name}: ожидается число")
    if not low <= value <= high:
        raise Invalid(f"{name}: ожидается {low}..{high}")
    return float(value)


def _bool(value: Any, name: str) -> bool:
    if not isinstance(value, bool):
        raise Invalid(f"{name}: ожидается да/нет")
    return value


def _str(value: Any, name: str, max_len: int = 200) -> str:
    if not isinstance(value, str) or len(value) > max_len:
        raise Invalid(f"{name}: ожидается строка")
    return value


def _choice(value: Any, allowed: tuple[str, ...], name: str) -> str:
    if value not in allowed:
        raise Invalid(f"{name}: ожидается одно из {', '.join(allowed)}")
    return value


# Ключ -> проверка значения. Только эти ключи можно менять через API.
_VALIDATORS: dict[str, dict[str, Callable[[Any], Any]] | Callable[[Any], Any]] = {
    "ssh": {
        "port": lambda v: _int(v, 1, 65535, "ssh.port"),
        "strict_host_checking": lambda v: _bool(v, "ssh.strict_host_checking"),
        "command_timeout": lambda v: _int(v, 5, 300, "ssh.command_timeout"),
        "connect_timeout": lambda v: _int(v, 1, 60, "ssh.connect_timeout"),
        "locale": lambda v: _str(v, "ssh.locale", 64).strip(),
    },
    "network": {
        "thread_count": lambda v: _int(v, *THREAD_COUNT_RANGE, "network.thread_count"),
        "ping_interval": lambda v: _int(v, 5, 300, "network.ping_interval"),
        "ping_timeout": lambda v: _float(v, 0.5, 10.0, "network.ping_timeout"),
    },
    "execution": {
        "thread_count": lambda v: _int(v, *THREAD_COUNT_RANGE, "execution.thread_count"),
    },
    # Хранилище образов разделов (core/hosts/clone/store.py): пусто - <данные ядра>/images.
    "images": {
        "directory": lambda v: _str(v, "images.directory", 1024).strip(),
        # Образы ISO для установки системы с консоли DNO Recovery: пусто - <папка образов>/iso.
        "iso_directory": lambda v: _str(v, "images.iso_directory", 1024).strip(),
    },
    # Приём подключений DNO Recovery (core/hosts/partitions/recovery_server.py): Recovery, запущенный вручную,
    # сам подключается к ядру на этот порт.
    "recovery": {
        "listen_enabled": lambda v: _bool(v, "recovery.listen_enabled"),
        "listen_port": lambda v: _int(v, 1, 65535, "recovery.listen_port"),
        # Пароль консоли Recovery, загруженного на хосте вручную: в config.conf и в recovery.conf хостов
        # лежит только хэш scrypt (hash_password), «********» оставляет прежний, пусто - без пароля.
        "console_password": lambda v: _str(v, "recovery.console_password", 256),
    },
    "log": {
        "level": lambda v: _choice(v, logging_setup.LEVELS, "log.level"),
        "journal_level": lambda v: _choice(v, logging_setup.LEVELS, "log.journal_level"),
        "repeat_limit": lambda v: _int(v, *logging_setup.REPEAT_LIMIT_RANGE, "log.repeat_limit"),
    },
}



def _read_fallback(value: Any, default: Any) -> Any:
    """Значение при чтении, не прошедшее проверку записи.

    Числа читаются без проверки диапазона (их могли записать прежние версии и
    перенесённые данные), а поле окна само ограничивает показ: число верного типа
    отдаётся как есть. Остальное (неверный тип, NaN) заменяется значением по умолчанию.
    """
    if isinstance(default, bool) or isinstance(value, bool):
        return copy.deepcopy(default)
    if isinstance(default, int) and isinstance(value, int):
        return value
    if isinstance(default, float) and isinstance(value, (int, float)) and math.isfinite(value):
        return float(value)
    return copy.deepcopy(default)


# Серверы VNC, которые ставит мастер настройки.
VNC_SERVERS = ("kmsvnc", "x11vnc", "krfb")
# Версия пакета kmsvnc для подписи в списке серверов (пакет ставит мастер, этап E).
KMSVNC_VERSION = "0.0.6-17"

ChangeListener = Callable[[str, dict[str, Any]], None]
_MISSING = object()


class SettingsStore:
    def __init__(self, db: Database, on_change: ChangeListener | None = None,
                 machine: "SettingsStore | None" = None) -> None:
        self._db = db
        self._lock = threading.RLock()
        self._on_change = on_change
        # Хранилище службы: у пользовательского runtime машинные параметры (core/storage/machine.py)
        # читаются из него, а запись их без прав отклоняется. Без него хранилище владеет всем.
        self._machine = machine
        # Документ настроек в памяти: ядро - единственный писатель своей базы.
        self._cache: dict[str, Any] | None = None
        self._generation = 0
        # Признак файла config.conf (время, размер) на момент последнего чтения или записи нами.
        self._signature: tuple[int, int] | None = None
        # Машинные изменения администратора, ожидающие записи в хранилище службы (по потокам).
        self._forward = threading.local()

    @property
    def database(self) -> Database:
        return self._db

    @property
    def locked(self) -> bool:
        """Машинные параметры здесь только для чтения: их хозяин - хранилище службы."""
        return self._machine is not None

    def _effective(self, data: dict[str, Any]) -> dict[str, Any]:
        """Документ пользователя с машинными параметрами службы (у владельца - он сам)."""
        if self._machine is None:
            return data
        from core.storage import machine

        return machine.overlay(data, self._machine.document())

    # --- База -----------------------------------------------------------------

    def reload(self) -> None:
        """Забыть кэш: данные базы изменены в обход хранилища (миграция, импорт)."""
        with self._lock:
            self._cache = None
            self._generation += 1

    def _load(self) -> dict[str, Any]:
        if self._cache is None:
            self._signature = self._db.config.signature()
            self._cache = self._db.read_settings()
        return self._cache

    def external_changes(self) -> list[str]:
        """Правка config.conf вручную: ключи документа, которые отличаются от памяти.

        Кэш обновляется; пусто - файл не менялся или правка совпала с тем, что уже в памяти.
        """
        signature = self._db.config.signature()
        with self._lock:
            if signature == self._signature:
                return []
            self._signature = signature
            try:
                fresh = self._db.read_settings()
            except StorageError:
                return []
            current = self._cache if self._cache is not None else {}
            keys = sorted(key for key in set(fresh) | set(current)
                          if fresh.get(key, _MISSING) != current.get(key, _MISSING))
            if keys:
                self._cache = fresh
                self._generation += 1
            return keys

    def _read(self) -> dict[str, Any]:
        with self._lock:
            return copy.deepcopy(self._load())

    def _write(self, data: dict[str, Any]) -> None:
        """Записать изменённые разделы и удалить пропавшие одной транзакцией."""
        with self._lock:
            current = self._load()
            if self._machine is not None:
                from core import context
                from core.storage import machine

                if context.machine_admin():
                    # Администратор работает с данными пользователя: машинные изменения уходят в хранилище
                    # службы (после записи и вне блокировки, см. _notify), остальное - в файл пользователя.
                    data, changes = machine.split_write(current, data, self._machine.document())
                    if changes:
                        self._forward.changes = [*getattr(self._forward, "changes", []), changes]
                else:
                    data = machine.guard_write(current, data, self._machine.document())
            changed = {key: value for key, value in data.items() if current.get(key, _MISSING) != value}
            deleted = [key for key in current if key not in data]
            if not changed and not deleted:
                return
            self._db.write_settings(changed, deleted)
            self._signature = self._db.config.signature()
            self._cache = copy.deepcopy(data)
            self._generation += 1

    def apply_machine_changes(self, changes: dict[str, Any]) -> None:
        """Изменения машинных параметров от администратора, который работает с данными пользователя."""
        from core.storage import machine

        with self._lock:
            self._write(machine.apply_changes(self._read(), changes))
        self._notify("settings", {"keys": sorted(changes)})

    def _flush_forward(self) -> None:
        pending, self._forward.changes = getattr(self._forward, "changes", []), []
        if pending and self._machine is not None:
            for changes in pending:
                self._machine.apply_machine_changes(changes)

    def _notify(self, kind: str, details: dict[str, Any]) -> None:
        self._flush_forward()
        if self._on_change is not None:
            try:
                self._on_change(kind, details)
            except Exception:  # noqa: BLE001 - подписчик не отменяет сохранённое
                log.exception("Ошибка обработчика изменения настроек")

    # --- Настройки интерфейса -------------------------------------------------

    def ui_settings(self) -> dict[str, Any]:
        """Разделы, которые показывает клиент, со значениями по умолчанию."""
        with self._lock:
            try:
                data = self._effective(self._read())
            except StorageError:
                data = {}
        out: dict[str, Any] = {}
        for key, default in DEFAULTS.items():
            if isinstance(default, dict):
                section = data.get(key) if isinstance(data.get(key), dict) else {}
                merged: dict[str, Any] = {}
                for sub, sub_default in default.items():
                    value = section.get(sub, sub_default)
                    try:
                        merged[sub] = _VALIDATORS[key][sub](value)  # type: ignore[index]
                    except (Invalid, TypeError):
                        merged[sub] = _read_fallback(value, sub_default)
                out[key] = merged
            else:
                try:
                    out[key] = _VALIDATORS[key](data.get(key, default))  # type: ignore[operator]
                except (Invalid, TypeError):
                    out[key] = _read_fallback(data.get(key, default), default)
        return out

    def patch(self, changes: dict[str, Any]) -> dict[str, Any]:
        """Применить изменения известных ключей; вернуть новые ui_settings."""
        if not isinstance(changes, dict):
            raise Invalid("Ожидается объект изменений")
        validated: dict[str, Any] = {}
        for key, value in changes.items():
            rule = _VALIDATORS.get(key)
            if rule is None:
                raise Invalid(f"Неизвестная настройка: {key}")
            if isinstance(rule, dict):
                if not isinstance(value, dict):
                    raise Invalid(f"{key}: ожидается объект")
                section: dict[str, Any] = {}
                for sub, sub_value in value.items():
                    if sub not in rule:
                        raise Invalid(f"Неизвестная настройка: {key}.{sub}")
                    section[sub] = rule[sub](sub_value)
                validated[key] = section
            else:
                validated[key] = rule(value)
        recovery = validated.get("recovery")
        if recovery and "console_password" in recovery:
            plain = recovery.pop("console_password")
            if plain != PASSWORD_UNCHANGED:
                recovery["console_password"] = secrets.hash_password(plain) if plain else ""
        with self._lock:
            data = self._read()
            for key, value in validated.items():
                if isinstance(value, dict):
                    current = data.get(key) if isinstance(data.get(key), dict) else {}
                    current.update(value)
                    data[key] = current
                else:
                    data[key] = value
            self._write(data)
        self._notify("settings", {"keys": sorted(validated)})
        return self.ui_settings()

    # --- Миниатюры и VNC ------------------------------------------------------------

    def signature(self) -> tuple[Any, ...]:
        """Признак смены настроек для кэшей читателей (растёт при каждой записи)."""
        machine = self._machine.signature() if self._machine is not None else None
        return self._generation, id(self._db), machine

    def document(self) -> dict[str, Any]:
        """Весь документ настроек для чтения; недоступная база - пустой документ."""
        with self._lock:
            try:
                return self._effective(self._read())
            except StorageError:
                return {}

    def section(self, name: str) -> dict[str, Any]:
        """Раздел документа (копия; нет или не объект - пустой); нечитаемый файл - StorageError."""
        with self._lock:
            value = self._effective(self._read()).get(name)
        return value if isinstance(value, dict) else {}

    def raw_document(self) -> dict[str, Any]:
        """Документ настроек как есть; недоступная база - ошибка (возврат после сбоя мастера)."""
        if self._db.error:
            raise StorageError(self._db.error)
        with self._lock:
            return self._effective(self._read())

    def replace_section(self, name: str, value: Any, notify_key: str,
                        also: Callable[[Any], None] | None = None) -> None:
        """Заменить раздел документа целиком, остальные разделы не трогаются.

        also(conn) - запись таблиц, связанных с разделом, в той же транзакции; признак смены
        настроек (signature) после неё растёт, даже если сам раздел не изменился.
        """
        with self._lock:
            self._update_section(name, value, also)
        self._notify("settings", {"keys": [notify_key]})

    def _update_section(self, name: str, value: Any, also: Callable[[Any], None] | None = None) -> None:
        """Записать раздел и связанные таблицы одной транзакцией (под блокировкой хранилища)."""
        data = self._read()
        data[name] = value
        try:
            with self._db.transaction() as conn:
                if also is not None:
                    also(conn)
                self._write(data)
        except BaseException:
            # Транзакция откатилась: кэш мог уже принять новый раздел.
            self._cache = None
            raise
        if also is not None:
            self._generation += 1

    def _network(self) -> dict[str, Any]:
        """Раздел network (копия; не объект - пустой)."""
        section = self._read().get("network")
        return section if isinstance(section, dict) else {}

    def _read_list(self, name: str) -> list[dict[str, Any]]:
        """Записи списка окна; недоступная база - пусто."""
        from core.storage import lists

        try:
            return lists.read_list(self._db, name)
        except StorageError:
            return []

    def restore_document(self, data: dict[str, Any]) -> None:
        """Записать документ целиком (возврат прежних настроек после сбоя сохранения мастера)."""
        with self._lock:
            self._write(data)
        self._notify("settings", {"keys": ["veyon", "vnc"]})

    def thumbnails(self) -> dict[str, Any]:
        """Раздел thumbnails со значениями по умолчанию и переносом старых ключей."""
        return asdict(load_thumbnail_config(self.document()))

    def set_thumbnails(self, changes: Any) -> dict[str, Any]:
        """Частичное изменение раздела thumbnails; связи проверяются на полном снимке."""
        if not isinstance(changes, dict):
            raise Invalid("Ожидается объект изменений")
        with self._lock:
            data = self._read()
            try:
                # База - действующие значения (у пользователя в службе с машинными параметрами службы).
                merged = merge_thumbnail_settings(load_thumbnail_config(self._effective(data)), changes)
            except ValueError as exc:
                raise Invalid(str(exc)) from None
            data["thumbnails"] = asdict(merged)
            self._write(data)
        self._notify("settings", {"keys": ["thumbnails"]})
        return asdict(merged)

    def vnc(self) -> dict[str, Any]:
        """Общие порт и пароль VNC (раздел vnc). Пароль нужен окну «Настройки VNC»;
        в базе он защищён core.secrets (назначение VNC_PASSWORD), здесь - открытый."""
        document = self.document()
        section = document.get("vnc")
        section = section if isinstance(section, dict) else {}
        port = section.get("port", 5900)
        return {
            "vnc_port": port if type(port) is int and 1 <= port <= 65535 else 5900,
            "vnc_password": reveal_vnc_password(document, self._db.box),
            # Вход по паролю для сторонних клиентов VNC; ядро входит в kmsvnc по TLS без пароля.
            "vnc_password_login": section.get("password_login", True) is not False,
            "kmsvnc_version": KMSVNC_VERSION,
        }

    def set_vnc(self, port: Any = None, password: Any = None, password_login: Any = None) -> dict[str, Any]:
        """Изменить порт, пароль VNC и вход по паролю; None - оставить, пустой пароль - без пароля."""
        changes: dict[str, Any] = {}
        if password_login is not None:
            if type(password_login) is not bool:
                raise Invalid("Вход по паролю VNC - да или нет")
            changes["password_login"] = password_login
        if port is not None:
            if type(port) is not int or not 1 <= port <= 65535:
                raise Invalid("Порт VNC должен быть от 1 до 65535")
            changes["port"] = port
        if password is not None:
            if not isinstance(password, str) or len(password) > 1024:
                raise Invalid("Пароль VNC должен быть строкой")
            changes["password"] = password
        with self._lock:
            data = self._read()
            section = data.get("vnc") if isinstance(data.get("vnc"), dict) else {}
            if "password" in changes:
                # Тот же пароль не перешифровывается: раздел не меняется без нужды.
                if changes["password"] == reveal_vnc_password(data, self._db.box):
                    changes["password"] = section.get("password", "")
                elif changes["password"]:
                    changes["password"] = secrets.protect(changes["password"], VNC_PASSWORD, self._db.box)
            section.update(changes)
            data["vnc"] = section
            self._write(data)
        self._notify("settings", {"keys": ["vnc"]})
        return self.vnc()

    def scanner_settings(self) -> dict[str, Any]:
        """Настройки сканера хостов (раздел network) и порты сканирования (таблица scanner_ports)."""
        from core.scanner.ports import DEFAULT_PORTS

        network = self.document().get("network")
        network = network if isinstance(network, dict) else {}

        def number(key: str, low: float, high: float, default: Any, kind: type = int) -> Any:
            value = network.get(key, default)
            if kind is int:
                ok = type(value) is int and low <= value <= high
            else:
                ok = type(value) in (int, float) and low <= value <= high
            return value if ok else default

        threads = number("scanner_thread_count", 1, 128, 32)
        if threads & (threads - 1):
            threads = 32
        backend = network.get("scanner_ping_backend")
        # Порты - список пар [порт, включён] в порядке файла: объект JSON на стороне
        # клиента (QJsonObject) упорядочил бы ключи как строки.
        # Пустая таблица - порты по умолчанию.
        ports: list[list[Any]] = ([[row["port"], row["enabled"]] for row in self._read_list("scanner_ports")]
                                  or [[p, v] for p, v in DEFAULT_PORTS.items()])
        return {
            "thread_count": threads,
            "ping_timeout_ms": number("scanner_ping_timeout_ms", 100, 10000, 1000),
            "ping_backend": backend if backend in ("system", "icmplib") else "system",
            "port_scan_timeout": float(number("port_scan_timeout", 0.05, 60, 1.0, float)),
            "ports": ports,
        }

    def set_scanner(self, changes: dict[str, Any]) -> dict[str, Any]:
        """Сохранить снимок настроек сканера одной записью; неверное значение - отказ целиком."""
        from core.scanner.ports import parse_port_pairs
        from core.storage import lists

        ranges = {"thread_count": (1, 128), "ping_timeout_ms": (100, 10000)}
        update: dict[str, Any] = {}
        ports: list[dict[str, Any]] | None = None
        for key, value in changes.items():
            if value is None:
                continue
            if key == "ping_backend":
                if value not in ("system", "icmplib"):
                    raise Invalid("Способ пинга: допустимы system и icmplib")
                update["scanner_ping_backend"] = value
            elif key == "ports":
                ports = [{"port": port, "enabled": enabled} for port, enabled in parse_port_pairs(value).items()]
            elif key in ranges:
                low, high = ranges[key]
                if type(value) is not int or not low <= value <= high:
                    raise Invalid(f"{key}: допустимый диапазон {low}..{high}")
                if key == "thread_count" and value & (value - 1):
                    raise Invalid("Число потоков должно быть степенью двойки")
                update[f"scanner_{key}"] = value
            else:
                raise Invalid(f"Неизвестная настройка сканера: {key}")
        if update or ports is not None:
            with self._lock:
                section = self._network()
                section.update(update)
                self._update_section("network", section, None if ports is None else
                                     lambda conn: lists.write_list(conn, "scanner_ports", ports))
            self._notify("settings", {"keys": ["scanner"]})
        return self.scanner_settings()

    def pinger_settings(self) -> dict[str, Any]:
        """Список пингера (таблица pinger_hosts): хосты, отмеченные и цвета кривых (#RRGGBB);
        пустой список - 8.8.8.8."""
        rows = self._read_list("pinger_hosts")
        if not rows:
            return {"hosts": ["8.8.8.8"], "checked": [], "colors": {}}
        return {"hosts": [row["host"] for row in rows], "checked": [row["host"] for row in rows if row["checked"]],
                "colors": {row["host"]: row["color"] for row in rows if row["color"]}}

    def set_pinger(self, changes: dict[str, Any]) -> dict[str, Any]:
        """Сохранить список пингера целиком (хосты, отмеченные, цвета)."""
        hosts = changes.get("hosts")
        checked = changes.get("checked")
        colors = changes.get("colors")
        if (not isinstance(hosts, list) or not all(isinstance(h, str) for h in hosts)
                or not isinstance(checked, list) or not all(isinstance(h, str) for h in checked)
                or not isinstance(colors, dict) or not all(isinstance(c, str) for c in colors.values())):
            raise Invalid("Список пингера: hosts и checked - списки строк, colors - объект строк")
        from core.storage import lists

        # Пустые адреса и повторы отбрасываются, цвет не в формате #RRGGBB - без цвета.
        marked = {host.strip() for host in checked}
        rows, _skipped = lists.clean_list("pinger_hosts", [
            {"host": host, "checked": host.strip() in marked, "color": colors.get(host, colors.get(host.strip(), ""))}
            for host in hosts])
        with self._lock:
            with self._db.transaction() as conn:
                lists.write_list(conn, "pinger_hosts", rows)
        self._notify("settings", {"keys": ["pinger"]})
        return self.pinger_settings()

    def topology_settings(self) -> dict[str, Any]:
        """Настройки карты сети в ядре: размеры пулов скана (поля `network.topology_*`, повреждённые - по
        умолчанию) и подписи узлов (таблица topology_names). Остальное хранит клиент."""
        from core.net.topology_settings import NODE_NAMES, normalize_settings

        section = self.document().get("network")
        result = normalize_settings(section if isinstance(section, dict) else {})
        result[NODE_NAMES] = {row["address"]: row["name"] for row in self._read_list("topology_names")}
        return result

    def set_topology(self, changes: dict[str, Any]) -> dict[str, Any]:
        """Сохранить размеры пулов и подписи узлов; всё проверяется до записи, ошибка - отказ без записи."""
        from core.net.topology_settings import NODE_NAMES, validate_option
        from core.storage import lists

        if not isinstance(changes, dict):
            raise Invalid("Настройки карты - объект")
        try:
            checked = {name: validate_option(name, value) for name, value in changes.items()}
        except ValueError as error:
            raise Invalid(str(error)) from None
        names = checked.pop(NODE_NAMES, None)
        with self._lock:
            section = self._network()
            section.update(checked)
            self._update_section("network", section, None if names is None else lambda conn: lists.write_list(
                conn, "topology_names", [{"address": address, "name": label} for address, label in names.items()]))
        self._notify("settings", {"keys": ["topology"]})
        return self.topology_settings()

    def veyon_settings(self) -> dict[str, Any]:
        """Настройки интеграции Veyon (раздел veyon): способ связи с хостами, ключ, WebAPI."""
        section = self.document().get("veyon")
        section = section if isinstance(section, dict) else {}
        url = section.get("webapi_url")
        key = section.get("key_name")
        transport = section.get("transport")
        limit = section.get("webapi_connection_limit")
        port = section.get("server_port")
        return {
            "webapi_url": url if isinstance(url, str) and url else "http://localhost:11080/api/v1/",
            "key_name": key if isinstance(key, str) else "teacher",
            "transport": transport if transport in VEYON_TRANSPORTS else "native",
            "webapi_connection_limit": limit if type(limit) is int and limit > 0 else 32,
            "server_port": port if type(port) is int and 1 <= port <= 65535 else 11100,
        }

    def set_veyon(self, changes: dict[str, Any]) -> dict[str, Any]:
        """Изменить настройки Veyon; отсутствующее поле не меняется."""
        allowed: dict[str, Any] = {}
        for key, value in changes.items():
            if value is None:
                continue
            if key in ("webapi_url", "key_name"):
                if not isinstance(value, str):
                    raise Invalid(f"{key} должен быть строкой")
                allowed[key] = value.strip()
            elif key == "transport":
                if value not in VEYON_TRANSPORTS:
                    raise Invalid("Способ связи с Veyon: native, webapi или cli")
                allowed[key] = value
            elif key == "webapi_connection_limit":
                if type(value) is not int or value not in (32, 64, 128, 256, 512, 1024):
                    raise Invalid("Лимит соединений WebAPI: 32, 64, 128, 256, 512 или 1024")
                allowed[key] = value
            elif key == "server_port":
                if type(value) is not int or not 1 <= value <= 65535:
                    raise Invalid("Порт Veyon Server должен быть от 1 до 65535")
                allowed[key] = value
            else:
                raise Invalid(f"Неизвестная настройка Veyon: {key}")
        if allowed:
            with self._lock:
                data = self._read()
                section = data.get("veyon") if isinstance(data.get("veyon"), dict) else {}
                section.update(allowed)
                data["veyon"] = section
                self._write(data)
            self._notify("settings", {"keys": ["veyon"]})
        return self.veyon_settings()

