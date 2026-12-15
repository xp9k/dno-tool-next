"""SSH-ключи и known_hosts ядра.

Источник ключей задаёт runtime (`configure`):
- ядро пользовательских данных - файлы ~/.ssh пользователя (`DNO_SSH_DIR` в тестах), ключ
  по умолчанию - выбор пользователя (параметр `default_key` раздела `[ssh]` в config.conf);
- ядро системных данных (служба, администратор) - хранилище ключей ядра: таблица базы
  `ssh_keys` (core/storage/key_store.py, закрытые ключи защищены core.secrets), ключ по
  умолчанию - отметка в таблице. Ключ ядра указывается именем; путь `<каталог ключей>/<имя>`
  (ssh_dir) - только его обозначение для окон, файла нет. known_hosts ядра системных данных -
  файл в этом каталоге.
Без выбора ключ по умолчанию - первый существующий из id_ed25519, id_rsa, id_ecdsa.
"""

from __future__ import annotations

import base64
import io
import logging
import os
import struct
import time
import zipfile
from pathlib import Path
from collections.abc import Callable
from typing import Any

from core import context
from core.errors import CoreError, Invalid, NotFound

log = logging.getLogger(__name__)

KEY_TYPE_NAMES = {
    "id_ed25519": "ssh-ed25519",
    "id_rsa": "ssh-rsa",
    "id_ecdsa": "ecdsa-sha2-nistp256",
}
KEY_FILE_NAMES = {"ed25519": "id_ed25519", "rsa": "id_rsa", "ecdsa": "id_ecdsa"}


class NeedName(CoreError):
    """Тип ключа не определён по имени файла: нужно базовое имя от человека."""

    code = "need_name"
    status = 422

    def __init__(self, message: str, default: str) -> None:
        super().__init__(message)
        self.default = default

    def details(self) -> dict:
        return {"default": self.default}


class _KeyState:
    """Источник ключей одного runtime: каталог SSH, хранилище ключей ядра, выбор по умолчанию."""

    def __init__(self) -> None:
        self.directory: Path | None = None
        self.core_store: Any = None
        self.default_choice: Callable[[], str] = lambda: ""


def _state() -> _KeyState:
    return context.current().state("ssh_keys", _KeyState)


def configure(directory: Path | None, *, core_store: Any = None,
              default_choice: Callable[[], str] | None = None) -> None:
    """Каталог SSH, хранилище ключей ядра (CoreKeyStore или None - файлы каталога) и
    источник выбранного ключа по умолчанию (только для файлов)."""
    state = _state()
    state.directory = Path(directory) if directory is not None else None
    state.core_store = core_store
    state.default_choice = default_choice or (lambda: "")


def uses_core_store() -> bool:
    """Ключи берутся из хранилища ключей ядра, а не из ~/.ssh пользователя."""
    return _state().core_store is not None


def core_store() -> Any:
    """Хранилище ключей ядра (CoreKeyStore); без него - Invalid."""
    if _state().core_store is None:
        raise Invalid("Хранилище ключей ядра есть только при работе с системными данными")
    return _state().core_store


def user_ssh_dir() -> Path:
    override = os.environ.get("DNO_SSH_DIR", "").strip()
    return Path(override) if override else Path.home() / ".ssh"


def ssh_dir() -> Path:
    if _state().directory is not None:
        return _state().directory
    return user_ssh_dir()


def chosen_default() -> str:
    try:
        name = _state().default_choice() or ""
    except Exception:  # noqa: BLE001 - нечитаемый выбор: порядок по умолчанию
        name = ""
    return name if name and os.path.basename(name) == name else ""


def detect_key_type(name: str) -> str | None:
    base = os.path.basename(name)
    for prefix, type_name in KEY_TYPE_NAMES.items():
        if base == prefix or base.startswith(prefix + "."):
            return type_name
    return None


def default_key_name() -> str:
    """Имя ключа по умолчанию (хранилище ядра: ключей нет - пусто)."""
    if _state().core_store is not None:
        return _state().core_store.default_name()
    return default_key_path().name


def default_key_path() -> Path:
    """Выбранный ключ; без выбора - id_ed25519 > id_rsa > id_ecdsa, если нет ни одного - id_ed25519.

    У хранилища ключей ядра - обозначение ключа `<каталог ключей>/<имя>` (файла нет)."""
    if _state().core_store is not None:
        return ssh_dir() / (_state().core_store.default_name() or "id_ed25519")
    chosen = chosen_default()
    if chosen and (ssh_dir() / chosen).is_file():
        return ssh_dir() / chosen
    for name in ("id_ed25519", "id_rsa", "id_ecdsa"):
        path = ssh_dir() / name
        if path.exists():
            return path
    return ssh_dir() / "id_ed25519"


def _load_private_key(path: Path):
    import paramiko

    for cls in (paramiko.Ed25519Key, paramiko.RSAKey, paramiko.ECDSAKey):
        try:
            return cls.from_private_key_file(str(path))
        except Exception:  # noqa: BLE001 - пробуем следующий формат
            continue
    return None


def _public_line(path: Path) -> str:
    key = _load_private_key(path)
    if key is None:
        raise Invalid("Закрытый ключ не читается (неизвестный формат или пароль)")
    return f"{key.get_name()} {key.get_base64()} dno-tool-generated-key\n"


def _pair_match(priv: Path, pub: Path) -> bool:
    try:
        key = _load_private_key(priv)
        if key is None:
            return False
        derived = f"{key.get_name()} {key.get_base64()}"
        return derived == " ".join(pub.read_text(encoding="utf-8").strip().split()[:2])
    except Exception:  # noqa: BLE001
        return False


def _own(path: Path) -> None:
    if os.name != "nt":
        try:
            os.chmod(path, 0o600 if not path.name.endswith(".pub") else 0o644)
        except OSError:
            pass


MAX_KEY_BYTES = 1024 * 1024


def _write_secure(path: Path, data: bytes, mode: int) -> None:
    """Записать файл сразу с нужными правами (без окна с правами по umask): временный файл O_EXCL, rename."""
    tmp = path.with_name(f".{path.name}.dno-tmp")
    try:
        tmp.unlink()
    except FileNotFoundError:
        pass
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0), mode)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
            fh.flush()
            os.fsync(fh.fileno())
        if os.name != "nt":
            os.chmod(tmp, mode)
        os.replace(tmp, path)
    except BaseException:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise


def _key_mode(path: Path) -> int:
    """0600 для закрытого ключа, 0644 для .pub."""
    return 0o644 if path.name.endswith(".pub") else 0o600


def _zip_entry(name: str) -> zipfile.ZipInfo:
    """Запись архива с правами файла (закрытый ключ - 0600 при распаковке unzip)."""
    info = zipfile.ZipInfo(name, date_time=time.localtime()[:6])
    info.compress_type = zipfile.ZIP_DEFLATED
    info.external_attr = (0o100000 | _key_mode(Path(name))) << 16
    return info


def _write_zip(target: str, fill) -> None:
    """Архив с закрытым ключом: файл создаётся с правами 0600, существующий заменяется."""
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED) as archive:
        fill(archive)
    path = Path(target)
    _write_secure(path, buffer.getvalue(), 0o600)


def tighten_private(path: Path) -> str:
    """Закрытый ключ, доступный группе или остальным, - привести к 0600 (как требует OpenSSH).

    Возвращает "fixed" (исправлено), "unsafe" (права небезопасны и исправить не удалось: чужой файл)
    или "" (права в порядке или проверка не применима: Windows, нет файла)."""
    if os.name == "nt":
        return ""
    try:
        mode = path.stat().st_mode & 0o777
    except OSError:
        return ""
    if not mode & 0o077:
        return ""
    try:
        os.chmod(path, 0o600)
    except OSError:
        log.warning("Закрытый ключ %s доступен другим пользователям (%o), исправить права не удалось", path, mode)
        return "unsafe"
    log.warning("Права закрытого ключа %s были %o, исправлены на 600", path, mode)
    return "fixed"


def _safe_name(name: str) -> str:
    base = os.path.basename(name)
    if not base or base != name or base in (".", ".."):
        raise Invalid(f"Недопустимое имя ключа: {name!r}")
    return base


def _core_listing() -> list[dict[str, Any]]:
    """Ключи хранилища ядра в виде строк списка ключей."""
    default = _state().core_store.default_name()
    keys = []
    for row in _state().core_store.rows():
        public = row["public_key"]
        parts = public.split()
        try:
            fingerprint = fingerprint_of_blob(base64.b64decode(parts[1])) if len(parts) >= 2 else ""
        except ValueError:
            fingerprint = ""
        keys.append({"name": row["name"], "type": row["type"] or detect_key_type(row["name"]) or "",
                     "has_priv": True, "has_pub": bool(public), "pair_match": bool(public),
                     "is_default": row["name"] == default, "fingerprint": fingerprint})
    return keys


def scan_keys() -> list[dict[str, Any]]:
    """Пары ключей в ~/.ssh (у ядра системных данных - ключи хранилища ядра)."""
    if _state().core_store is not None:
        return _core_listing()
    directory = ssh_dir()
    try:
        entries = sorted(os.listdir(directory))
    except OSError:
        return []
    default = os.path.normpath(str(default_key_path()))
    keys, seen = [], set()
    for entry in entries:
        name = entry[:-4] if entry.endswith(".pub") else entry
        type_name = detect_key_type(name)
        if type_name is None or name in seen:
            continue
        seen.add(name)
        priv, pub = directory / name, directory / (name + ".pub")
        has_priv, has_pub = priv.is_file(), pub.is_file()
        perms = tighten_private(priv) if has_priv else ""
        keys.append(
            {
                "name": name,
                "type": type_name,
                "has_priv": has_priv,
                "has_pub": has_pub,
                "perms": perms,
                "pair_match": has_priv and has_pub and _pair_match(priv, pub),
                "is_default": has_priv and os.path.normpath(str(priv)) == default,
                "fingerprint": key_fingerprint(priv if has_priv else None, pub if has_pub else None),
            }
        )
    return keys


def generate_key(key_type: str) -> str:
    """Создать пару; при занятом имени - <имя>.dno_<n>. Вернуть имя созданного ключа."""
    if key_type not in KEY_FILE_NAMES:
        raise Invalid(f"Неизвестный тип ключа: {key_type}")
    if _state().core_store is not None:
        pair = generate_in_memory(key_type)
        names = {row["name"] for row in _state().core_store.rows()}
        base = KEY_FILE_NAMES[key_type]
        suffix = 0
        while (name := base if suffix == 0 else f"{base}.dno_{suffix}") in names:
            suffix += 1
        return store_private(name, pair["private"])["name"]
    import paramiko

    directory = ssh_dir()
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    if key_type == "ed25519":
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
        from cryptography.hazmat.primitives.serialization import (
            Encoding,
            NoEncryption,
            PrivateFormat,
            PublicFormat,
        )

        priv = Ed25519PrivateKey.generate()
        priv_bytes = priv.private_bytes(Encoding.PEM, PrivateFormat.OpenSSH, NoEncryption())
        raw = priv.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
        kind = b"ssh-ed25519"
        blob = struct.pack(">I", len(kind)) + kind + struct.pack(">I", len(raw)) + raw
        pub_line = f"ssh-ed25519 {base64.b64encode(blob).decode()} dno-tool-generated-key\n"
    else:
        key = paramiko.ECDSAKey.generate() if key_type == "ecdsa" else paramiko.RSAKey.generate(4096)
        buffer = io.StringIO()
        key.write_private_key(buffer)
        priv_bytes = buffer.getvalue().encode("utf-8")
        pub_line = f"{key.get_name()} {key.get_base64()} dno-tool-generated-key\n"
    base = KEY_FILE_NAMES[key_type]
    suffix = 0
    while True:
        name = base if suffix == 0 else f"{base}.dno_{suffix}"
        priv_path, pub_path = directory / name, directory / (name + ".pub")
        if priv_path.exists() or pub_path.exists():
            suffix += 1
            continue
        try:
            fd = os.open(priv_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0), 0o600)
        except FileExistsError:
            suffix += 1
            continue
        with os.fdopen(fd, "wb") as fh:
            fh.write(priv_bytes)
        pub_path.write_text(pub_line, encoding="utf-8")
        _own(priv_path)
        _own(pub_path)
        return name


def delete_key(name: str) -> int:
    name = _safe_name(name)
    if _state().core_store is not None:
        if not _state().core_store.delete(name):
            raise NotFound("Нет такого ключа.")
        return 1
    removed = 0
    for path in (ssh_dir() / name, ssh_dir() / (name + ".pub")):
        if path.is_file():
            path.unlink()
            removed += 1
    if not removed:
        raise NotFound("Нет файлов для удаления.")
    return removed


def export_key(name: str, target: str) -> str:
    name = _safe_name(name)
    if _state().core_store is not None:
        row = _state().core_store.get(name)
        private = _state().core_store.private_text(name) if row else ""
        if not private:
            raise NotFound("Нет ключа для экспорта.")
        def fill(archive):
            archive.writestr(_zip_entry(name), private if private.endswith("\n") else private + "\n")
            if row["public_key"]:
                archive.writestr(_zip_entry(name + ".pub"), row["public_key"] + "\n")

        _write_zip(target, fill)
        return target
    files = [p for p in (ssh_dir() / name, ssh_dir() / (name + ".pub")) if p.is_file()]
    if not files:
        raise NotFound("Нет файлов ключей для экспорта.")
    def fill(archive):
        for path in files:
            archive.writestr(_zip_entry(path.name), path.read_bytes())

    _write_zip(target, fill)
    return target


def export_bytes(name: str) -> tuple[str, bytes]:
    """ZIP с ключом в памяти (в хранилище ядра - закрытая и открытая часть): имя файла и содержимое."""
    name = _safe_name(name)
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w", zipfile.ZIP_DEFLATED) as archive:
        if _state().core_store is not None:
            row = _state().core_store.get(name)
            private = _state().core_store.private_text(name) if row else ""
            if not private:
                raise NotFound("Нет ключа для экспорта.")
            archive.writestr(_zip_entry(name), private if private.endswith("\n") else private + "\n")
            if row["public_key"]:
                archive.writestr(_zip_entry(name + ".pub"), row["public_key"] + "\n")
        else:
            files = [p for p in (ssh_dir() / name, ssh_dir() / (name + ".pub")) if p.is_file()]
            if not files:
                raise NotFound("Нет файлов ключей для экспорта.")
            for path in files:
                archive.writestr(_zip_entry(path.name), path.read_bytes())
    return name + ".zip", buffer.getvalue()


def import_content(private: str, name: str = "") -> dict[str, Any]:
    """Ключ по содержимому закрытой части (клиент сам читает файл пользователя): в хранилище ядра или
    в каталог ключей, смотря что использует ядро. Без имени - стандартное по типу ключа (занятое другим
    ключом - с суффиксом .dno_N); такой же ключ под любым именем - прежний, без дубля."""
    if name:
        return store_private(name, private)
    key = _parse_private(private)
    fingerprint = fingerprint_of_blob(key.asbytes())
    existing = scan_keys()
    for entry in existing:
        if entry["fingerprint"] == fingerprint and entry["has_priv"]:
            return {"name": entry["name"], "fingerprint": fingerprint, "type": key.get_name()}
    kind = {"ssh-ed25519": "ed25519", "ssh-rsa": "rsa"}.get(key.get_name(), "ecdsa")
    base = KEY_FILE_NAMES[kind]
    taken = {entry["name"] for entry in existing}
    suffix = 0
    while (candidate := base if suffix == 0 else f"{base}.dno_{suffix}") in taken:
        suffix += 1
    return store_private(candidate, private)


def public_text(name: str) -> dict[str, str]:
    """Открытый ключ для копирования на хосты: строка и отпечаток (файлы - из .pub или из закрытого)."""
    name = _safe_name(name)
    if _state().core_store is not None:
        row = _state().core_store.get(name)
        if row is None:
            raise NotFound("Нет такого ключа.")
        line = row["public_key"]
    else:
        pub = ssh_dir() / (name + ".pub")
        priv = ssh_dir() / name
        if pub.is_file():
            line = pub.read_text(encoding="utf-8", errors="replace").strip()
        elif priv.is_file():
            line = _public_line(priv).strip()
        else:
            raise NotFound("Нет такого ключа.")
    return {"public": line, "fingerprint": key_info(public=line)["fingerprint"]}


def import_key(source: str, name: str | None = None) -> str:
    """Импорт архива или файла ключа; вернуть базовое имя."""
    src = Path(source)
    if not src.is_file():
        raise NotFound(f"Файл не найден: {source}")
    if _state().core_store is not None:
        return _import_to_core(src, name)
    directory = ssh_dir()
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    if zipfile.is_zipfile(src):
        with zipfile.ZipFile(src) as archive:
            names = [n for n in archive.namelist() if not n.endswith("/")]
            privs = [n for n in names if not n.endswith(".pub") and os.path.basename(n) in KEY_TYPE_NAMES]
            pubs = [n for n in names if n.endswith(".pub")]
            if not privs and not pubs:
                raise Invalid("В архиве не найдено файлов известных SSH-ключей (id_ed25519, id_rsa, id_ecdsa).")
            for entry in privs + pubs:
                target = directory / os.path.basename(entry)
                if archive.getinfo(entry).file_size > MAX_KEY_BYTES:
                    raise Invalid(f"Файл «{entry}» в архиве слишком велик для ключа")
                _write_secure(target, archive.read(entry), _key_mode(target))
            return os.path.basename(privs[0]) if privs else os.path.basename(pubs[0])[:-4]
    filename = src.name
    if filename.endswith(".pub"):
        base = filename[:-4]
        if base not in KEY_TYPE_NAMES:
            if not name:
                raise NeedName(_need_name_text(filename), "imported")
            base = _safe_name(name)
        target = directory / (base + ".pub")
        _write_secure(target, src.read_bytes(), 0o644)
        return base
    base = filename if filename in KEY_TYPE_NAMES else None
    if base is None:
        if not name:
            default = filename if detect_key_type(filename) else "imported"
            raise NeedName(_need_name_text(filename), default)
        base = _safe_name(name)
    target = directory / base
    _write_secure(target, src.read_bytes(), 0o600)
    pub = directory / (base + ".pub")
    if not pub.exists():
        try:
            pub.write_text(_public_line(target), encoding="utf-8")
            _own(pub)
        except (Invalid, OSError):
            pass  # без открытого ключа импорт закрытого не отменяется
    return base


def _import_to_core(src: Path, name: str | None) -> str:
    """Импорт в хранилище ключей ядра: нужен закрытый ключ (открытый выводится из него)."""
    if zipfile.is_zipfile(src):
        with zipfile.ZipFile(src) as archive:
            privs = [n for n in archive.namelist()
                     if not n.endswith("/") and not n.endswith(".pub") and os.path.basename(n) in KEY_TYPE_NAMES]
            if not privs:
                raise Invalid("В архиве нет закрытого ключа (id_ed25519, id_rsa, id_ecdsa): "
                              "хранилищу ядра нужен закрытый ключ.")
            for entry in privs:
                store_private(os.path.basename(entry), archive.read(entry).decode("utf-8", "replace"))
            return os.path.basename(privs[0])
    filename = src.name
    if filename.endswith(".pub"):
        raise Invalid("Хранилищу ключей ядра нужен закрытый ключ, а не открытый.")
    base = filename if detect_key_type(filename) else None
    if base is None:
        if not name:
            raise NeedName(_need_name_text(filename), "imported")
        base = _safe_name(name)
    try:
        text = src.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        raise Invalid(f"Файл ключа не читается: {exc}") from None
    return store_private(base, text)["name"]


def _need_name_text(filename: str) -> str:
    return (
        f"Не удалось определить тип ключа «{filename}».\n"
        "Введите базовое имя (например, id_ed25519):"
    )


def extract_public(name: str) -> str:
    name = _safe_name(name)
    if _state().core_store is not None:
        raise Invalid("Открытый ключ хранилища ядра хранится вместе с закрытым.")
    priv = ssh_dir() / name
    if not priv.is_file():
        raise NotFound("У выбранного ключа нет закрытого файла.")
    pub = ssh_dir() / (name + ".pub")
    pub.write_text(_public_line(priv), encoding="utf-8")
    _own(pub)
    return str(pub)


# --- known_hosts ------------------------------------------------------------------


def known_hosts_path() -> Path:
    return ssh_dir() / "known_hosts"


def read_known_hosts() -> list[dict[str, str]]:
    """Записи known_hosts: хост, тип ключа, ключ (пустые строки и комментарии пропускаются)."""
    path = known_hosts_path()
    if not path.is_file():
        return []
    entries = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        parts = stripped.split()
        if len(parts) < 3:
            continue
        entries.append({"host": parts[0], "type": parts[1], "key": parts[2]})
    return entries


def write_known_hosts(entries: list[dict[str, str]]) -> None:
    lines = []
    for entry in entries:
        host, kind, key = (str(entry.get(k, "")).strip() for k in ("host", "type", "key"))
        if not host or not kind or not key or any(" " in v or "\n" in v for v in (host, kind, key)):
            raise Invalid("Неверная запись known_hosts")
        lines.append(f"{host} {kind} {key}")
    path = known_hosts_path()
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    tmp = path.with_name(".known_hosts.tmp")
    tmp.write_text("\n".join(lines) + ("\n" if lines else ""), encoding="utf-8")
    os.replace(tmp, path)

# --- Отпечатки и разбор ключей по содержимому ------------------------------------------


def fingerprint_of_blob(blob: bytes) -> str:
    """Отпечаток как у ssh-keygen -l: SHA256:<base64 без =>."""
    import hashlib

    return "SHA256:" + base64.b64encode(hashlib.sha256(blob).digest()).decode("ascii").rstrip("=")


def key_fingerprint(priv: Path | None, pub: Path | None) -> str:
    """Отпечаток пары: по открытому файлу, иначе по закрытому; не читается - пусто."""
    try:
        if pub is not None:
            parts = pub.read_text(encoding="utf-8").split()
            if len(parts) >= 2:
                return fingerprint_of_blob(base64.b64decode(parts[1]))
        if priv is not None:
            key = _load_private_key(priv)
            if key is not None:
                return fingerprint_of_blob(key.asbytes())
    except (OSError, ValueError):
        pass
    return ""


def _parse_private(text: str):
    """paramiko.PKey из текста закрытого ключа; ключ с паролем - Invalid."""
    import paramiko

    for cls in (paramiko.Ed25519Key, paramiko.RSAKey, paramiko.ECDSAKey):
        try:
            return cls.from_private_key(io.StringIO(text))
        except paramiko.PasswordRequiredException:
            raise Invalid("Ключ защищён паролем: ядро не может его использовать") from None
        except Exception:  # noqa: BLE001 - пробуем следующий формат
            continue
    raise Invalid("Закрытый ключ не читается (неизвестный формат)")


def key_info(private: str = "", public: str = "") -> dict[str, Any]:
    """Сведения о ключе по содержимому: тип, отпечаток, открытый ключ, совпадение пары."""
    out: dict[str, Any] = {"type": "", "fingerprint": "", "public": "", "pair_match": None, "encrypted": False}
    derived = ""
    if private:
        try:
            key = _parse_private(private)
        except Invalid as exc:
            out["encrypted"] = "паролем" in exc.message
            out["error"] = exc.message
        else:
            derived = f"{key.get_name()} {key.get_base64()}"
            out.update(type=key.get_name(), fingerprint=fingerprint_of_blob(key.asbytes()), public=derived)
    if public:
        parts = public.split()
        if len(parts) >= 2:
            try:
                fp = fingerprint_of_blob(base64.b64decode(parts[1]))
            except ValueError:
                fp = ""
            if not out["fingerprint"]:
                out.update(type=parts[0], fingerprint=fp, public=" ".join(parts[:2]))
            if derived:
                out["pair_match"] = derived == " ".join(parts[:2])
    return out


def generate_in_memory(key_type: str) -> dict[str, str]:
    """Новая пара без записи на диск: клиент сам сохраняет её в ~/.ssh пользователя."""
    if key_type not in KEY_FILE_NAMES:
        raise Invalid(f"Неизвестный тип ключа: {key_type}")
    import paramiko

    if key_type == "ed25519":
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
        from cryptography.hazmat.primitives.serialization import Encoding, NoEncryption, PrivateFormat

        private = Ed25519PrivateKey.generate().private_bytes(Encoding.PEM, PrivateFormat.OpenSSH,
                                                              NoEncryption()).decode("ascii")
    else:
        key = paramiko.ECDSAKey.generate() if key_type == "ecdsa" else paramiko.RSAKey.generate(4096)
        buffer = io.StringIO()
        key.write_private_key(buffer)
        private = buffer.getvalue()
    parsed = _parse_private(private)
    public = f"{parsed.get_name()} {parsed.get_base64()} dno-tool-generated-key\n"
    return {"private": private, "public": public, "name": KEY_FILE_NAMES[key_type],
            "fingerprint": fingerprint_of_blob(parsed.asbytes())}


def store_private(name: str, private: str) -> dict[str, Any]:
    """Записать ключ (содержимое) в хранилище ключей ядра под именем name; вернуть сведения.

    Тот же ключ под тем же именем - без изменений, другой - Invalid. Первый ключ хранилища
    становится ключом по умолчанию."""
    name = _safe_name(name)
    if detect_key_type(name) is None:
        raise Invalid("Имя ключа должно начинаться с id_ed25519, id_rsa или id_ecdsa")
    key = _parse_private(private)
    fingerprint = fingerprint_of_blob(key.asbytes())
    if _state().core_store is not None:
        if _state().core_store.get(name) is not None:
            existing = _state().core_store.private_text(name)
            if not existing or fingerprint_of_blob(_parse_private(existing).asbytes()) != fingerprint:
                raise Invalid(f"В хранилище ядра уже есть другой ключ «{name}»")
        else:
            text = private if private.endswith("\n") else private + "\n"
            _state().core_store.add(name, key.get_name(), text, f"{key.get_name()} {key.get_base64()}", "dno-tool-core-key")
        return {"name": name, "fingerprint": fingerprint, "type": key.get_name()}
    directory = ssh_dir()
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    priv, pub = directory / name, directory / (name + ".pub")
    if priv.exists() and key_fingerprint(priv, None) != fingerprint:
        raise Invalid(f"В хранилище ядра уже есть другой ключ «{name}»")
    _write_secure(priv, (private if private.endswith("\n") else private + "\n").encode("utf-8"), 0o600)
    pub.write_text(f"{key.get_name()} {key.get_base64()} dno-tool-core-key\n", encoding="utf-8")
    _own(pub)
    return {"name": name, "fingerprint": fingerprint, "type": key.get_name()}


# --- Ключ по имени (для входа и мастера) -------------------------------------------------


def private_key_text(name: str) -> str:
    """Открытый текст закрытого ключа хранилища ядра по имени (нет - пусто)."""
    if _state().core_store is None or not name:
        return ""
    return _state().core_store.private_text(name)


def public_key_line(name: str) -> str:
    """Строка открытого ключа хранилища ядра по имени (нет - пусто)."""
    if _state().core_store is None or not name:
        return ""
    row = _state().core_store.get(name)
    return row["public_key"] if row else ""
