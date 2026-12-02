"""Пути данных, общие для ядра и клиента.

Два места хранения:
- пользовательское `~/.dno-tool/` (`DNO_HOME` переопределяет его в тестах);
- системное (`DNO_SYSTEM_HOME` переопределяет его в тестах): в Windows `%ProgramData%/dno-tool/`,
  в Linux и при запуске из исходников - `<папка программы>/data/`.

Переносная сборка Windows (вариант сборки, `portable_build`) выбора не имеет: оба каталога - одна
папка `<папка программы>/data/` (`portable_dir`, единственное место, где она определяется).

В каждом: база `data.db` и служебные файлы ядра в `core/` (обнаружение, токен,
блокировка, журналы, ключ секретов) и параметры в `config.conf` (разделы INI). В пользовательском
каталоге в `config.conf` есть ещё раздел [storage] (выбор места хранения) и разделы [ui.*]
(состояние окон клиента); отдельных файлов настроек нет.

Файлы dno-tool (`hosts.json`, `commands.json`, `settings.json`) читает только перенос
данных (`legacy_*`).
"""

from __future__ import annotations

import os
import sys
from pathlib import Path

# Переменная окружения переопределяет пользовательский каталог (тесты, несколько профилей).
DATA_DIR_ENV = "DNO_HOME"
# Переменная окружения переопределяет системный каталог (тесты, снимки).
SYSTEM_DIR_ENV = "DNO_SYSTEM_HOME"
DEFAULT_DIR_NAME = ".dno-tool"
SYSTEM_DIR_NAME = "data"
# Признак переносной сборки ядра Windows: файл внутри сборки PyInstaller (кладёт packaging/dno-core.spec
# при DNO_PORTABLE=1). Системные данные такой сборки - в папке программы.
PORTABLE_BUILD_FLAG = "dno-portable"
# Каталог системных данных Windows внутри %ProgramData%.
PROGRAM_DATA_DIR_NAME = "dno-tool"
# Блокировка dno-tool (QLockFile) и клиента dno-tool: один файл на обе программы.
DNO_TOOL_LOCK_NAME = "dno-tool.lock"


def user_dir() -> Path:
    """Пользовательский каталог: `DNO_HOME`, у переносной сборки - её папка данных, иначе `~/.dno-tool`."""
    override = os.environ.get(DATA_DIR_ENV, "").strip()
    if override:
        return Path(override).expanduser()
    return portable_dir() or Path.home() / DEFAULT_DIR_NAME


def data_dir() -> Path:
    """Пользовательский каталог (прежнее имя)."""
    return user_dir()


def program_dir() -> Path:
    """Каталог программы: исполняемого файла сборки или корня репозитория."""
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    return Path(__file__).resolve().parent.parent


def portable_build() -> bool:
    """Ядро собрано как переносная сборка Windows (вариант сборки, а не настройка: клиент той же
    сборки собран с DNO_PORTABLE, служба и клиент одной копии выбирают один каталог)."""
    bundle = getattr(sys, "_MEIPASS", None)
    return bool(getattr(sys, "frozen", False) and bundle and (Path(bundle) / PORTABLE_BUILD_FLAG).is_file())


def portable_dir() -> Path | None:
    """Единственный каталог данных переносной сборки (`<папка программы>/data`); у остальных - None.

    Клиент повторяет его в `paths::portableDir` (опция CMake DNO_PORTABLE)."""
    return program_dir() / SYSTEM_DIR_NAME if portable_build() else None


def program_data_dir() -> Path:
    """Системные данные установленной сборки Windows: `%ProgramData%/dno-tool`."""
    root = os.environ.get("ProgramData", "").strip() or os.environ.get("ALLUSERSPROFILE", "").strip()
    return Path(root or "C:/ProgramData") / PROGRAM_DATA_DIR_NAME


def system_dir() -> Path:
    """Системный каталог: `DNO_SYSTEM_HOME`, у переносной сборки - её папка данных, в Windows
    `%ProgramData%/dno-tool`, иначе (Linux, запуск из исходников) `<папка программы>/data`."""
    override = os.environ.get(SYSTEM_DIR_ENV, "").strip()
    if override:
        return Path(override).expanduser()
    fixed = portable_dir()
    if fixed is not None:
        return fixed
    if os.name == "nt" and getattr(sys, "frozen", False):
        return program_data_dir()
    return program_dir() / SYSTEM_DIR_NAME


_active: Path | None = None


def set_active_dir(base: Path) -> None:
    """Каталог данных, с которым работает этот процесс ядра (задаёт runtime)."""
    global _active
    _active = Path(base)


def active_dir() -> Path:
    """Каталог данных процесса: заданный runtime или пользовательский."""
    return _active or user_dir()


def core_dir(base: Path | None = None) -> Path:
    """Служебные файлы ядра в каталоге данных."""
    return (base or user_dir()) / "core"


def run_dir(base: Path | None = None) -> Path:
    """Служебные файлы ядра (прежнее имя)."""
    return core_dir(base)


def database_file(base: Path | None = None) -> Path:
    return (base or user_dir()) / "data.db"


def secret_key_file(base: Path | None = None) -> Path:
    """Ключ защиты секретов хранилища."""
    return core_dir(base) / "secret.key"


def system_keys_dir(base: Path | None = None) -> Path:
    """Каталог SSH ядра системных данных: known_hosts и обозначение ключей хранилища ядра
    (сами ключи - в таблице базы ssh_keys)."""
    return (base or system_dir()) / "keys"


def config_file(base: Path | None = None) -> Path:
    """Файл параметров `config.conf` (INI) каталога данных: разделы настроек ядра; в пользовательском
    каталоге ещё раздел [storage] с выбором места хранения."""
    return (base or user_dir()) / "config.conf"


def discovery_file(base: Path | None = None) -> Path:
    """Файл обнаружения: адрес, порт и идентификатор запуска ядра."""
    return core_dir(base) / "core.json"


def token_file(base: Path | None = None) -> Path:
    """Токен доступа к API, права только у владельца."""
    return core_dir(base) / "core.token"


def lock_file(base: Path | None = None) -> Path:
    """Блокировка единственного ядра на каталог данных."""
    return core_dir(base) / "core.lock"


def logs_dir(base: Path | None = None) -> Path:
    return core_dir(base) / "logs"


def dno_tool_lock_file(base: Path | None = None) -> Path:
    """QLockFile dno-tool и клиента dno-tool (всегда в пользовательском каталоге)."""
    return user_dir() / DNO_TOOL_LOCK_NAME if base is None else base / DNO_TOOL_LOCK_NAME


# --- Файлы прежних версий: только для переноса данных -----------------------------------

def legacy_hosts_file(source: Path) -> Path:
    return source / "hosts.json"


def legacy_commands_file(source: Path) -> Path:
    return source / "commands.json"


def legacy_settings_file(source: Path) -> Path:
    return source / "settings.json"


