"""Выбор места хранения: пользовательские или системные данные.

Пользовательские - `~/.dno-tool`, системные - `<папка программы>/data` (protocol.paths).
Системные данные доступны только процессу с правами администратора (служба, клиент,
запущенный от администратора). Порядок выбора:

1. служба (`--service`) - всегда системные;
2. явный выбор в `~/.dno-tool/config.conf` (раздел `[core]`, ключ `storage`): `user`, `system` или путь к
   папке данных. Путь к пользовательской или системной папке равен её выбору, другая папка пока не
   поддерживается (выбор не применяется, причина). "system" без прав администратора не применяется,
   берутся пользовательские данные и причина;
3. без выбора: администратор - системные, иначе пользовательские. При `DNO_HOME` (тесты,
   отдельный профиль) без выбора - пользовательские.

Переносная сборка Windows (`paths.portable_build`) выбора не имеет: всегда системные данные в папке
программы (`paths.portable_dir`), без прав администратора и без ограничения прав на папку.

`DNO_ASSUME_ADMIN=1` - считать процесс администраторским (тесты системного режима).
"""

from __future__ import annotations

import logging
import os
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from protocol import paths

log = logging.getLogger(__name__)

USER = "user"
SYSTEM = "system"
KINDS = (USER, SYSTEM)
ASSUME_ADMIN_ENV = "DNO_ASSUME_ADMIN"
NOT_ADMIN = "Системные данные доступны только при запуске от имени администратора"
# Где лежит выбор места хранения в config.conf пользователя.
CHOICE_SECTION = "core"
CHOICE_KEY = "storage"


@dataclass(frozen=True)
class StorageLocation:
    kind: str
    base: Path
    # Почему выбор человека не применён (пусто - применён).
    reason: str = ""


def is_admin() -> bool:
    if os.environ.get(ASSUME_ADMIN_ENV, "").strip() == "1":
        return True
    from core.elevation import is_running_elevated

    return is_running_elevated()


def config_file_for(owner: Any = None) -> Path:
    """config.conf пользователя клиента (для ядра от root - в его профиле, а не в /root)."""
    from core import session_user
    from core.storage.configfile import FILE_NAME

    return session_user.user_data_dir(owner) / FILE_NAME


def read_ui_value(section: str, key: str, owner: Any = None) -> str:
    """Значение `key` раздела `section` из config.conf; пусто, если файла или ключа нет."""
    try:
        text = config_file_for(owner).read_text(encoding="utf-8-sig")
    except OSError:
        return ""
    current = None
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            current = stripped[1:-1]
        elif current == section and stripped.startswith(key + "="):
            return stripped[len(key) + 1:].strip()
    return ""


def write_ui_value(section: str, key: str, value: str, owner: Any = None) -> None:
    """Записать значение в config.conf, не трогая остальное (раздел [storage] пишут и ядро, и клиент)."""
    path = config_file_for(owner)
    try:
        text = path.read_bytes().decode("utf-8-sig")
    except OSError:
        text = ""
    newline = "\r\n" if "\r\n" in text else "\n"
    lines = text.splitlines()
    entry = f"{key}={value}"
    start = next((i for i, line in enumerate(lines) if line.strip() == f"[{section}]"), None)
    if start is None:
        if lines and lines[-1].strip():
            lines.append("")
        lines += [f"[{section}]", entry]
    else:
        end = next((i for i in range(start + 1, len(lines)) if lines[i].strip().startswith("[")), len(lines))
        found = next((i for i in range(start + 1, end) if lines[i].strip().startswith(key + "=")), None)
        if found is not None:
            lines[found] = entry
        else:
            lines.insert(end, entry)
            if end < len(lines) - 1 and lines[end + 1].strip():
                pass
    from core.storage.files import atomic_write_text

    atomic_write_text(path, newline.join(lines) + newline)


def _same_dir(a: Path, b: Path) -> bool:
    return os.path.normcase(os.path.abspath(a)) == os.path.normcase(os.path.abspath(b))


def parse_choice(value: str, owner: Any = None) -> tuple[str, str]:
    """Значение [core] storage -> (вид, причина, если выбор не применяется).

    `user`, `system` или путь к папке данных; пусто - выбора нет. Путь к пользовательской или
    системной папке равен её виду; произвольная папка пока не поддерживается.
    """
    from core.storage.configfile import decode_value

    decoded = decode_value(value)
    text = decoded.strip() if isinstance(decoded, str) else ""
    if not text or text in KINDS:
        return text, ""
    folder = Path(text).expanduser()
    if folder.is_absolute():
        for kind in KINDS:
            if _same_dir(folder, base_for(kind, owner)):
                return kind, ""
    return "", f"Папка данных «{text}» не поддерживается: доступны пользовательские и системные данные"


def choice(owner: Any = None) -> str:
    return parse_choice(read_ui_value(CHOICE_SECTION, CHOICE_KEY, owner), owner)[0]


def write_choice(kind: str, owner: Any = None) -> None:
    write_ui_value(CHOICE_SECTION, CHOICE_KEY, kind, owner)


def base_for(kind: str, owner: Any = None) -> Path:
    if kind == SYSTEM:
        return paths.system_dir()
    from core import session_user

    return session_user.user_data_dir(owner)


def resolve(*, service: bool = False, override: str = "") -> StorageLocation:
    if service or paths.portable_build():
        return StorageLocation(SYSTEM, paths.system_dir())
    reason = ""
    if override in KINDS:
        selected = override
    else:
        selected, reason = parse_choice(read_ui_value(CHOICE_SECTION, CHOICE_KEY))
        if reason:
            log.warning("%s", reason)
    if selected == SYSTEM:
        if is_admin():
            return StorageLocation(SYSTEM, paths.system_dir())
        return StorageLocation(USER, paths.user_dir(), NOT_ADMIN)
    if selected == USER:
        return StorageLocation(USER, paths.user_dir())
    if os.environ.get(paths.DATA_DIR_ENV, "").strip():
        return StorageLocation(USER, paths.user_dir(), reason)
    if is_admin():
        return StorageLocation(SYSTEM, paths.system_dir(), reason)
    return StorageLocation(USER, paths.user_dir(), reason)


def system_access() -> tuple[bool, str]:
    """(можно ли работать с системными данными, причина отказа)."""
    if not paths.portable_build() and not is_admin():
        return False, NOT_ADMIN
    base = paths.system_dir()
    try:
        paths.core_dir(base).mkdir(parents=True, exist_ok=True)
        probe = paths.core_dir(base) / ".write-test"
        probe.write_text("x", encoding="ascii")
        probe.unlink()
    except OSError as exc:
        return False, f"Нет доступа к {base}: {exc}"
    return True, ""


def protect_system_dir(base: Path) -> None:
    """Права системного каталога: только SYSTEM/Administrators (Windows) или root (Linux)."""
    try:
        base.mkdir(parents=True, exist_ok=True)
        if paths.portable_build():
            # Папка переносной сборки принадлежит тому, кто её распаковал: её открывает и клиент без прав.
            return
        if os.environ.get(ASSUME_ADMIN_ENV, "").strip() == "1":
            # Администратор только имитируется (тесты): процесс без прав потерял бы доступ.
            return
        if os.name == "nt":
            import subprocess

            subprocess.run(
                ["icacls", str(base), "/inheritance:r", "/grant:r", "*S-1-5-18:(OI)(CI)F",
                 "*S-1-5-32-544:(OI)(CI)F"],
                capture_output=True, timeout=30, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
            )
        else:
            os.chmod(base, 0o700)
    except (OSError, ValueError) as exc:
        log.warning("Права системного каталога %s не выставлены: %s", base, exc)
