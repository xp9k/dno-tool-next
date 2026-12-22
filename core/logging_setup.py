"""Журнал ядра: файл `logs/core.log` с ротацией и stderr (у службы systemd stderr уходит в journald).

Уровни задаёт раздел `[log]` файла config.conf (`level` - файл, `journal_level` - stderr,
`repeat_limit` - сколько одинаковых записей пропускается за минуту), они применяются сразу после
изменения (`apply_settings`). В stderr по умолчанию только предупреждения и ошибки: подробный журнал
остаётся в файле с ротацией, а журнал системы не заполняется записями о каждом подключении.
"""

from __future__ import annotations

import copy
import logging
import logging.handlers
import os
import sys
import threading
import time
from pathlib import Path
from typing import Any

from protocol import paths

_FORMAT = "%(asctime)s %(levelname)s [%(threadName)s] %(name)s: %(message)s"
# В службе записи разных runtime идут в один журнал: подпись говорит, чья это запись.
_TENANT_FORMAT = "%(asctime)s %(levelname)s [%(threadName)s] <%(runtime)s> %(name)s: %(message)s"
# journald сам ставит время и имя процесса: в stderr службы только уровень, поток и сообщение.
_JOURNAL_FORMAT = "%(levelname)s [%(threadName)s] %(name)s: %(message)s"
_JOURNAL_TENANT_FORMAT = "%(levelname)s [%(threadName)s] <%(runtime)s> %(name)s: %(message)s"

LEVELS = ("DEBUG", "INFO", "WARNING", "ERROR")
DEFAULT_LEVEL = "INFO"
DEFAULT_JOURNAL_LEVEL = "WARNING"
DEFAULT_REPEAT_LIMIT = 10
REPEAT_LIMIT_RANGE = (0, 1000)
REPEAT_WINDOW = 60.0

# Библиотеки, которые пишут INFO на каждое соединение (paramiko: «Connected», «Authentication successful»):
# их записи ниже WARNING попадают в журнал только при уровне DEBUG.
_NOISY = ("paramiko", "httpx", "httpcore", "websockets", "asyncio", "PIL", "urllib3", "ldap3", "multipart",
          "watchfiles", "libav")

# Приоритеты sd-daemon(3): journald читает их из начала строки stderr.
_SYSLOG_PRIORITY = {logging.DEBUG: 7, logging.INFO: 6, logging.WARNING: 4, logging.ERROR: 3, logging.CRITICAL: 2}


class RuntimeFilter(logging.Filter):
    """Подпись runtime на записи; формат с подписью включается, когда runtime не один."""

    def filter(self, record: logging.LogRecord) -> bool:
        from core import context

        record.runtime = context.label()
        return True


class RepeatFilter(logging.Filter):
    """Ограничение одинаковых записей: не больше `limit` за окно с первой из них.

    Одинаковые - тот же журнал, уровень и шаблон сообщения (адрес хоста и другие аргументы не важны):
    недоступный хост в цикле опроса или сбой захвата миниатюр иначе давали запись на каждый хост каждый такт.
    Последняя пропущенная запись говорит, что дальше такие не выводятся, первая следующего окна - сколько
    пропущено. Трассировка исключения выводится только у первой записи окна, у остальных - тип и текст.
    `limit` 0 - без ограничения.
    """

    def __init__(self, limit: int = DEFAULT_REPEAT_LIMIT, window: float = REPEAT_WINDOW) -> None:
        super().__init__()
        self.limit = limit
        self.window = window
        self._lock = threading.Lock()
        # Ключ -> [начало окна, записей в окне, пропущено].
        self._seen: dict[tuple[str, int, str], list[float]] = {}

    def filter(self, record: logging.LogRecord) -> bool | logging.LogRecord:
        limit = self.limit
        if limit <= 0:
            return True
        key = (record.name, record.levelno, str(record.msg))
        now = time.monotonic()
        with self._lock:
            entry = self._seen.get(key)
            skipped = 0
            if entry is None or now - entry[0] >= self.window:
                if entry is not None:
                    skipped = int(entry[2])
                entry = [now, 0, 0]
                self._seen[key] = entry
                if len(self._seen) > 2000:
                    self._prune(now)
            entry[1] += 1
            count = int(entry[1])
            if count > limit:
                entry[2] += 1
                return False
        notes = []
        if skipped:
            notes.append(f"пропущено таких же записей за прошлое окно: {skipped}")
        if count == limit:
            notes.append(f"дальше такие записи не выводятся {self.window:.0f} с")
        if not notes and (count == 1 or not record.exc_info):
            return True
        # Запись общая для всех обработчиков: правится копия.
        out = copy.copy(record)
        message = record.getMessage()
        if count > 1 and record.exc_info:
            error = record.exc_info[1]
            if error is not None:
                message += f" ({type(error).__name__}: {error})"
            out.exc_info = None
            out.exc_text = None
        if notes:
            message += " [" + "; ".join(notes) + "]"
        out.msg = message
        out.args = None
        return out

    def _prune(self, now: float) -> None:
        for key in [key for key, entry in self._seen.items() if now - entry[0] >= self.window]:
            del self._seen[key]


class _JournalFormatter(logging.Formatter):
    """Строки stderr службы systemd с приоритетом `<N>`: journalctl -p и цвет уровней работают."""

    def format(self, record: logging.LogRecord) -> str:
        priority = _SYSLOG_PRIORITY.get(record.levelno, 6)
        text = super().format(record)
        # Каждая строка (и трассировки) - отдельная запись journald: приоритет у всех.
        return "\n".join(f"<{priority}>{line}" for line in text.split("\n"))


class _State:
    def __init__(self) -> None:
        self.stream: logging.Handler | None = None
        self.file: logging.Handler | None = None
        # Счётчик у каждого обработчика свой: общий считал бы одну запись дважды.
        self.repeat = RepeatFilter()
        self.stream_repeat = RepeatFilter()
        self.level = DEFAULT_LEVEL
        self.journal_level = DEFAULT_JOURNAL_LEVEL
        # Уровень файла из командной строки (--log-level) главнее раздела [log].
        self.forced_level: str | None = None


_state: _State | None = None


def _under_journald() -> bool:
    return bool(os.environ.get("JOURNAL_STREAM")) and sys.platform != "win32"


def _level(value: Any, default: str) -> str:
    text = str(value or "").strip().upper()
    return text if text in LEVELS else default


def setup_logging(base: Path, level: str | None = None) -> None:
    """Обработчики журнала процесса; `level` - уровень файла из командной строки (None - из настроек)."""
    global _state
    state = _State()
    if level:
        state.forced_level = _level(level, DEFAULT_LEVEL)
        state.level = state.forced_level
    root = logging.getLogger()
    for handler in list(root.handlers):
        root.removeHandler(handler)
    from core import context

    strict = context.is_strict()
    formatter = logging.Formatter(_TENANT_FORMAT if strict else _FORMAT)
    runtime_filter = RuntimeFilter()
    if sys.stderr is not None:
        # В Windows stderr в файл или канал иначе пишется в кодировке ANSI.
        try:
            sys.stderr.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass
        stream = logging.StreamHandler(sys.stderr)
        if _under_journald():
            stream.setFormatter(_JournalFormatter(_JOURNAL_TENANT_FORMAT if strict else _JOURNAL_FORMAT))
        else:
            stream.setFormatter(formatter)
        stream.addFilter(runtime_filter)
        stream.addFilter(state.stream_repeat)
        root.addHandler(stream)
        state.stream = stream
    try:
        log_dir = paths.logs_dir(base)
        log_dir.mkdir(parents=True, exist_ok=True)
        file_handler = logging.handlers.RotatingFileHandler(
            log_dir / "core.log", maxBytes=1024 * 1024, backupCount=3, encoding="utf-8"
        )
        file_handler.setFormatter(formatter)
        file_handler.addFilter(runtime_filter)
        file_handler.addFilter(state.repeat)
        root.addHandler(file_handler)
        state.file = file_handler
    except OSError as exc:
        root.warning("Журнал в файл недоступен: %s", exc)
    _state = state
    _apply_levels(state)


def _apply_levels(state: _State) -> None:
    file_level = logging.getLevelName(state.level)
    journal_level = logging.getLevelName(state.journal_level)
    if state.file is not None:
        state.file.setLevel(file_level)
    if state.stream is not None:
        state.stream.setLevel(journal_level)
    handlers = [h for h in (state.file, state.stream) if h is not None]
    root_level = min((h.level for h in handlers), default=file_level)
    logging.getLogger().setLevel(root_level)
    noisy = logging.NOTSET if root_level <= logging.DEBUG else logging.WARNING
    for name in _NOISY:
        logging.getLogger(name).setLevel(noisy)
    # Журнал доступа uvicorn выключен в конфигурации, здесь только шум низкого уровня.
    logging.getLogger("uvicorn.access").setLevel(logging.WARNING)


def apply_settings(section: Any) -> None:
    """Применить раздел `[log]` настроек; без setup_logging (тесты, встроенный запуск) ничего не делает."""
    state = _state
    if state is None:
        return
    section = section if isinstance(section, dict) else {}
    level = state.forced_level or _level(section.get("level"), DEFAULT_LEVEL)
    journal_level = _level(section.get("journal_level"), DEFAULT_JOURNAL_LEVEL)
    limit = section.get("repeat_limit", DEFAULT_REPEAT_LIMIT)
    if isinstance(limit, bool) or not isinstance(limit, int):
        limit = DEFAULT_REPEAT_LIMIT
    limit = max(REPEAT_LIMIT_RANGE[0], min(REPEAT_LIMIT_RANGE[1], limit))
    changed = (level, journal_level, limit) != (state.level, state.journal_level, state.repeat.limit)
    state.level, state.journal_level = level, journal_level
    state.repeat.limit = state.stream_repeat.limit = limit
    _apply_levels(state)
    if changed:
        logging.getLogger(__name__).info("Журнал: файл %s, stderr %s, одинаковых записей в минуту %s",
                                         level, journal_level, limit or "без ограничения")
