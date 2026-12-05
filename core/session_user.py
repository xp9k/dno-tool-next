"""Пользователь сеанса: от чьего имени ядро создаёт файлы вне своего каталога данных.

Клиент и ядро-служба в Linux могут работать от root (pkexec, systemd), но файлы пользователя
(экспорт, скачанное по SFTP, записи камер, ключи SSH) должны принадлежать учётной записи, где
запущен клиент. Два приёма:

- `drop_privileges`: ядро с хранилищем пользователя сбрасывает root целиком до старта потоков;
- `as_user`: ядро с системными данными остаётся root, а локальную часть операции выполняет
  рабочий поток под uid/gid пользователя (fsuid, fsgid и список групп действуют на один поток).

Вне Linux и без root всё это ничего не делает.
"""

from __future__ import annotations

import contextlib
import ctypes
import os
import platform
import stat
import sys
import threading
from dataclasses import dataclass
from pathlib import Path
from typing import Iterator

# Заголовок запроса: uid пользователя, у которого запущен клиент (gid и home ядро берёт из passwd).
CLIENT_UID_HEADER = "X-Client-Uid"

# Номера системного вызова setgroups: обёртка glibc рассылает смену группам всех потоков,
# а сырой вызов действует на вызывающий поток.
_SYS_SETGROUPS = {"x86_64": 116, "amd64": 116, "aarch64": 159, "arm64": 159, "riscv64": 206}

_state = threading.local()
_libc: ctypes.CDLL | None = None
_libc_failed = False


@dataclass(frozen=True)
class SessionUser:
    uid: int
    gid: int
    name: str
    home: str

    def groups(self) -> list[int]:
        """Дополнительные группы пользователя (с основной)."""
        try:
            return os.getgrouplist(self.name, self.gid)
        except OSError:
            return [self.gid]


def _is_root() -> bool:
    geteuid = getattr(os, "geteuid", None)
    return geteuid is not None and geteuid() == 0


def from_uid(uid: int) -> SessionUser | None:
    """Пользователь по uid из passwd; None для root и неизвестного uid."""
    if sys.platform == "win32" or uid <= 0:
        return None
    try:
        import pwd

        entry = pwd.getpwuid(uid)
    except (ImportError, KeyError, OverflowError):
        return None
    return SessionUser(entry.pw_uid, entry.pw_gid, entry.pw_name, entry.pw_dir)


def from_header(value: str | None) -> SessionUser | None:
    """Пользователь по заголовку клиента; None, если ядро не root (подменять нечем и незачем)."""
    if not value or not _is_root():
        return None
    try:
        return from_uid(int((value or "").strip()))
    except ValueError:
        return None


def from_environment() -> SessionUser | None:
    """Пользователь, запустивший программу через pkexec или sudo (процесс сейчас root)."""
    if not _is_root():
        return None
    for name in ("PKEXEC_UID", "SUDO_UID"):
        raw = os.environ.get(name)
        if raw:
            try:
                return from_uid(int(raw))
            except ValueError:
                return None
    runtime = os.environ.get("XDG_RUNTIME_DIR", "")
    if runtime.startswith("/run/user/"):
        try:
            return from_uid(os.stat(runtime).st_uid)
        except OSError:
            pass
    home = os.environ.get("HOME", "")
    if home and home != "/root":
        try:
            import pwd

            for entry in pwd.getpwall():
                if entry.pw_dir == home and entry.pw_uid != 0:
                    return from_uid(entry.pw_uid)
        except (ImportError, KeyError):
            pass
    return None


def share_bundle_dir(path: str | Path | None = None) -> None:
    """Каталог распаковки собранного ядра (PyInstaller onefile) открывается всем на чтение.

    Загрузчик создаёт `/tmp/_MEIxxxx` с правами 0700 владельца. Ядро от root, сбросившее права
    (`drop_privileges`) или работающее в потоке `as_user`, не прочитало бы оттуда ни модули
    Python (`base_library.zip`), ни расширения: ядро падало бы при первом ленивом импорте.
    Внутри только файлы самой программы, секретов нет.
    """
    if not _is_root():
        return
    target = Path(path) if path else Path(getattr(sys, "_MEIPASS", "") or "")
    if not str(target) or target == Path(".") or not target.name.startswith("_MEI") or not target.is_dir():
        return
    for current, _dirs, files in os.walk(target):
        try:
            os.chmod(current, 0o755)
        except OSError:
            continue
        for name in files:
            item = os.path.join(current, name)
            try:
                info = os.lstat(item)
                if stat.S_ISREG(info.st_mode):
                    mode = stat.S_IMODE(info.st_mode)
                    wanted = mode | 0o044 | (0o011 if mode & 0o100 else 0)  # читать всем, исполняемость сохраняется
                    if wanted != mode:
                        os.chmod(item, wanted)
            except OSError:
                pass


def user_data_dir(user: SessionUser | None) -> Path:
    """Пользовательский каталог данных клиента (`~/.dno-tool` его пользователя).

    Ядро-служба работает от root с HOME=/root, но выбор хранилища, источник миграции и копия
    данных относятся к профилю пользователя, у которого запущен клиент. `DNO_HOME` (тесты,
    отдельный профиль) задаёт каталог напрямую.
    """
    from protocol import paths

    fixed = paths.portable_dir()
    if fixed is not None and not os.environ.get(paths.DATA_DIR_ENV, "").strip():
        # Переносная сборка: данные всех пользователей - в папке программы.
        return fixed
    if user is not None and hasattr(user, "enter") and not os.environ.get(paths.DATA_DIR_ENV, "").strip():
        return Path(user.home) / paths.DEFAULT_DIR_NAME
    if (user is not None and user.uid != 0 and _is_root()
            and not os.environ.get(paths.DATA_DIR_ENV, "").strip()):
        return Path(user.home) / paths.DEFAULT_DIR_NAME
    return paths.user_dir()


def legacy_data_dir(user: SessionUser | None, client_home: str | None = None) -> Path:
    """Каталог данных dno-tool: `~/.dno-tool` пользователя клиента.

    dno-tool держит данные только в домашнем каталоге, поэтому место хранения этой программы
    (переносная сборка, системные данные) на него не влияет. `DNO_HOME` (тесты, отдельный профиль)
    задаёт каталог напрямую. Если ядро не знает пользователя клиента (служба Windows и клиент
    администратора с системными данными), берётся домашний каталог, который прислал клиент.
    """
    from protocol import paths

    override = os.environ.get(paths.DATA_DIR_ENV, "").strip()
    # Папка переносной сборки в DNO_HOME - её данные, а не профиль с файлами dno-tool.
    if override and Path(override).expanduser() != paths.portable_dir():
        return Path(override).expanduser()
    if user is not None and getattr(user, "home", ""):
        return Path(user.home) / paths.DEFAULT_DIR_NAME
    if client_home and client_home.strip():
        return Path(client_home.strip()) / paths.DEFAULT_DIR_NAME
    return Path.home() / paths.DEFAULT_DIR_NAME


def home_of(user: SessionUser | None) -> Path:
    """Домашний каталог пользователя сеанса, без него - обычный `Path.home()`."""
    return Path(user.home) if user is not None else Path.home()


def expand_user(path: str | Path, user: SessionUser | None) -> Path:
    """`~` и `~/...` раскрываются в каталог пользователя сеанса."""
    text = str(path)
    if user is not None and (text == "~" or text.startswith(("~/", "~\\"))):
        return Path(user.home) / text[2:] if len(text) > 1 else Path(user.home)
    return Path(text).expanduser()


def _syscalls() -> ctypes.CDLL | None:
    global _libc, _libc_failed
    if sys.platform == "win32":
        return None
    if _libc is None and not _libc_failed:
        try:
            _libc = ctypes.CDLL(None, use_errno=True)
        except OSError:
            _libc_failed = True
    return _libc


def _set_thread_groups(groups: list[int]) -> bool:
    libc = _syscalls()
    number = _SYS_SETGROUPS.get(platform.machine().lower())
    if libc is None or number is None:
        return False
    array = (ctypes.c_uint32 * max(1, len(groups)))(*groups)
    return libc.syscall(number, len(groups), array) == 0


def new_file_mode() -> int:
    """Права нового пользовательского файла: как у обычной программы пользователя (umask 022)."""
    if getattr(_state, "user", None) is not None:
        return 0o644
    mask = _process_umask()
    return 0o666 & ~mask


def new_dir_mode() -> int:
    """Права нового пользовательского каталога: 0755 от имени пользователя, иначе по umask процесса."""
    if getattr(_state, "user", None) is not None:
        return 0o755
    return 0o777 & ~_process_umask()


def adopt(path: str | Path, user: SessionUser | None) -> None:
    """Передать созданный root файл или каталог пользователю сеанса, если он ему ещё не принадлежит.

    Страховка на случай, когда `as_user` не сработал (смена прав не удалась): запись не должна
    оставлять в каталогах пользователя файлы root. Владельцем сразу становится пользователь
    внутри `as_user`, тогда ничего не делается.
    """
    if user is None or user.uid == 0 or not _is_root():
        return
    try:
        if os.lstat(path).st_uid != user.uid:
            os.chown(path, user.uid, user.gid, follow_symlinks=False)
    except OSError:
        pass  # файловая система без владельцев (NTFS, FAT): они заданы параметрами монтирования


_umask_cache: int | None = None


def _process_umask() -> int:
    global _umask_cache
    if _umask_cache is None:
        _umask_cache = os.umask(0o022)
        os.umask(_umask_cache)
    return _umask_cache


def current_user() -> SessionUser | None:
    """Пользователь, под которым сейчас работает этот поток (внутри `as_user`)."""
    return getattr(_state, "user", None)


@contextlib.contextmanager
def as_user(user: SessionUser | None) -> Iterator[None]:
    """Файловые операции потока выполняются от имени пользователя, затем возвращается root.

    Ничего не делает, если процесс не root, пользователя нет, он уже включён или смена не удалась
    (тогда операция идёт как раньше, а не падает: пользователь, чьи права не получилось
    применить, получает то же поведение, что и до этой защиты).
    """
    if hasattr(user, "enter"):
        # Пользователь Windows (служба от SYSTEM): поток принимает его токен на время блока.
        if getattr(_state, "user", None) is user:
            yield
            return
        previous = getattr(_state, "user", None)
        _state.user = user
        try:
            with user.enter():
                yield
        finally:
            _state.user = previous
        return
    if user is None or user.uid == 0 or not _is_root() or getattr(_state, "user", None) == user:
        yield
        return
    libc = _syscalls()
    if libc is None or not hasattr(libc, "setfsuid"):
        yield
        return
    saved_groups = os.getgroups()
    old_gid = libc.setfsgid(user.gid)
    if libc.setfsgid(-1) != user.gid:
        yield
        return
    groups_changed = _set_thread_groups(user.groups())
    old_uid = libc.setfsuid(user.uid)
    if libc.setfsuid(-1) != user.uid:
        libc.setfsgid(old_gid)
        if groups_changed:
            _set_thread_groups(saved_groups)
        yield
        return
    previous = getattr(_state, "user", None)
    previous_root = getattr(_state, "root", None)
    _state.user = user
    # Состояние потока до первого as_user: к нему возвращает as_root (вложенный as_user другого
    # пользователя его не затирает).
    _state.root = previous_root or (old_uid, old_gid, saved_groups, groups_changed)
    try:
        yield
    finally:
        _state.user = previous
        _state.root = previous_root
        libc.setfsuid(old_uid)  # root возвращается первым: без него не вернуть группы
        libc.setfsgid(old_gid)
        if groups_changed:
            _set_thread_groups(saved_groups)


@contextlib.contextmanager
def as_root() -> Iterator[None]:
    """Поток внутри `as_user` на время блока снова работает с правами процесса (root).

    Нужна там, где файл принадлежит ядру, а не пользователю: база и `config.conf` системного
    каталога данных, ключ секретов. Соединение SQLite открывается в том потоке, который
    обратился первым, и без этого оно в потоке пользователя не открылось бы (каталог 0700 root).
    Вне `as_user` и без root ничего не делает.
    """
    user = getattr(_state, "user", None)
    if user is not None and hasattr(user, "suspend"):
        _state.user = None
        try:
            with user.suspend():
                yield
        finally:
            _state.user = user
        return
    saved = getattr(_state, "root", None)
    libc = _syscalls()
    if user is None or saved is None or libc is None or not hasattr(libc, "setfsuid"):
        yield
        return
    old_uid, old_gid, groups, groups_changed = saved
    libc.setfsuid(old_uid)
    libc.setfsgid(old_gid)
    if groups_changed:
        _set_thread_groups(groups)
    _state.user = None
    try:
        yield
    finally:
        # Возврат к пользователю в том же порядке, что и вход в as_user: группа, группы, uid.
        libc.setfsgid(user.gid)
        _set_thread_groups(user.groups())
        libc.setfsuid(user.uid)
        _state.user = user


def as_identity(user: SessionUser | None) -> contextlib.AbstractContextManager[None]:
    """Файловые операции от имени пользователя (`as_user`) или, без него, от имени процесса (`as_root`)."""
    return as_user(user) if user is not None else as_root()


def chown_tree(path: Path, user: SessionUser | None) -> None:
    """Каталог и всё в нём - пользователю сеанса (данные, которые ядро от root скопировало в его профиль)."""
    if user is None or not _is_root() or not path.exists():
        return
    for item in [path, *path.rglob("*")]:
        try:
            os.chown(item, user.uid, user.gid, follow_symlinks=False)
        except OSError:
            pass


def drop_privileges(user: SessionUser | None = None) -> SessionUser | None:
    """Процесс root становится пользователем сеанса (до запуска потоков). Возвращает его или None."""
    user = user or from_environment()
    if user is None or not _is_root():
        return None
    os.initgroups(user.name, user.gid)
    os.setgid(user.gid)
    os.setuid(user.uid)
    os.environ.update({"HOME": user.home, "USER": user.name, "LOGNAME": user.name})
    for name in ("PKEXEC_UID", "SUDO_UID", "SUDO_GID", "SUDO_USER", "SUDO_COMMAND"):
        os.environ.pop(name, None)
    return user


def subprocess_identity(user: SessionUser | None) -> dict:
    """Параметры `subprocess.Popen`/`run` для запуска процесса от имени пользователя (root-ядро)."""
    if user is None or not _is_root():
        return {}
    return {"user": user.uid, "group": user.gid, "extra_groups": user.groups()}


def subprocess_env(user: SessionUser | None, env: dict[str, str] | None = None) -> dict[str, str] | None:
    """Окружение для процесса пользователя (HOME, USER, LOGNAME), None - без изменений."""
    if user is None or not _is_root():
        return env
    result = dict(os.environ if env is None else env)
    result.update({"HOME": user.home, "USER": user.name, "LOGNAME": user.name})
    for name in ("PKEXEC_UID", "SUDO_UID", "SUDO_GID", "SUDO_USER", "SUDO_COMMAND"):
        result.pop(name, None)
    return result
