"""Сборка Recovery из явного набора исходников и публикация проверенного комплекта."""

from __future__ import annotations

import argparse
import base64
import hashlib
import io
import json
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path
from typing import Any

from cryptography import x509

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from core.hosts.clone.remote_clone import recovery_uki, write_recovery_conf  # noqa: E402
from core.setup import recovery_keys  # noqa: E402

OUTPUT = ROOT / "dist/recovery"
FILES = ("recovery.efi", "recovery.img", "recovery.pub", "packages.lock")
RUNNER = "packaging/linux/build-recovery.sh"
SHARED = (
    "core/hosts/clone/remote_clone.py",
    "core/hosts/partitions/model.py",
    "core/hosts/partitions/efi.py",
    "core/hosts/partitions/grub.py",
    "core/nodes/crypto.py",
    "core/nodes/transport.py",
)


def inputs() -> dict[str, bytes]:
    """Только файлы среды и её сборщика. Версия клиента и данные оператора не входят."""
    paths = [ROOT / path for path in (*SHARED, RUNNER)]
    for name, patterns in {
        "app": ("*.py",), "builder": ("*.sh", "*.py"), "config": ("*.txt", "*.env"),
        "rootfs": ("dhcp", "init", "live-init"), "checks": ("*.sh", "*.py"),
    }.items():
        for pattern in patterns:
            paths.extend((ROOT / "recovery" / name).glob(pattern))
    return {
        p.relative_to(ROOT).as_posix(): p.read_bytes().replace(b"\r\n", b"\n")
        for p in sorted(paths)
    }


def snapshot(work: Path) -> str:
    """Снимок входов также определяет ключ кэша. В tar передаётся только публичный профиль."""
    source = inputs()
    profile = work / "recovery.conf"
    write_recovery_conf(str(profile), dict(peer="", port=recovery_keys.DEFAULT_PORT, public_key_cert=recovery_keys.public_certificate()))
    source["recovery.conf"] = profile.read_bytes()
    (work / "runner.sh").write_bytes(source[RUNNER])
    path = work / "source.tar"
    with tarfile.open(path, "w", format=tarfile.USTAR_FORMAT) as archive:
        for name, data in source.items():
            entry = tarfile.TarInfo(name)
            entry.size = len(data)
            archive.addfile(entry, io.BytesIO(data))
    return digest(path)


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def validate(folder: Path, source: str, profile: Path) -> dict[str, Any]:
    """Проверить файлы одной сборки, профиль USB, архитектуру и сертификат среды."""
    hashes = {name: digest(folder / name) for name in FILES}
    checksums = (folder / "SHA256SUMS").read_text(encoding="ascii").splitlines()
    if sorted(checksums) != sorted(f"{val}  {key}" for key, val in hashes.items()):
        raise ValueError("Контрольные суммы Recovery не совпадают")
    efi = (folder / "recovery.efi").read_bytes()
    if not recovery_uki(efi[:65536]):
        raise ValueError("Ожидался загрузочный образ UKI x86-64")
    usb = (folder / "recovery.img").read_bytes()
    if efi not in usb or profile.read_bytes() not in usb:
        raise ValueError("USB не содержит EFI или профиль текущего сборщика")
    agent = json.loads((folder / "recovery.pub").read_bytes())["agent"]
    cert = x509.load_der_x509_certificate(base64.b64decode(agent, validate=True))
    cert.verify_directly_issued_by(cert)
    config = dict(line.split("=", 1) for line in (ROOT / "recovery/config/system.env").read_text().splitlines() if "=" in line)
    return dict(schema=1, architecture="x86_64", kernel=config["KERNEL"], version=config["VERSION"],
                source=source, builder=recovery_keys.fingerprint(), files=hashes, agent=agent)


def publish(candidate: Path, output: Path) -> None:
    """Откатить переименование при ошибке. Чужие файлы в dist не удалять."""
    if output.is_symlink() or getattr(output, "is_junction", lambda: False)():
        raise ValueError(f"Недопустимый каталог результата: {output}")
    previous = candidate.parent / "previous"
    if output.exists():
        extra = {p.name for p in output.iterdir()} - {*FILES, "SHA256SUMS", "manifest.json", "recovery.conf"}
        if extra:
            raise ValueError(f"Посторонние файлы в {output}: {sorted(extra)}")
        output.rename(previous)
    try:
        candidate.rename(output)
    except BaseException:
        if previous.exists():
            previous.rename(output)
        raise


def wsl_path(path: Path) -> str:
    return f"/mnt/{path.drive[0].lower()}/{path.as_posix()[3:]}"


def build(distribution: str, mode: str) -> None:
    OUTPUT.parent.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".recovery-", dir=OUTPUT.parent) as tmp:
        work = Path(tmp)
        source = snapshot(work)
        profile = work / "recovery.conf"
        manifest = OUTPUT / "manifest.json"
        if manifest.is_file():
            previous_builder = json.loads(manifest.read_bytes())["builder"]
            if previous_builder != recovery_keys.fingerprint():
                raise ValueError("Комплект Recovery другого сборщика. Проверьте DNO_RECOVERY_KEY_FILE "
                                 "или сохраните dist/recovery отдельно перед сменой ключа.")
        if mode == "verify" or (mode == "normal" and manifest.is_file()):
            try:
                meta = json.loads(manifest.read_bytes())
                if meta != validate(OUTPUT, source, profile):
                    raise ValueError("Изменились исходники, ключ или файлы Recovery")
            except (OSError, ValueError, KeyError) as error:
                if mode == "verify":
                    raise
                print(f"Пересборка: {error}", flush=True)
            else:
                print("Проверенный комплект Recovery актуален:", source)
                return
        candidate = work / "candidate"
        subprocess.run(["wsl.exe", "-d", distribution, "-u", "root", "--exec", "bash",
                        wsl_path(work / "runner.sh"), wsl_path(work / "source.tar"),
                        mode, wsl_path(candidate)], check=True)
        meta = validate(candidate, source, profile)
        previous = OUTPUT / "recovery.pub"
        if previous.is_file() and json.loads(previous.read_bytes())["agent"] != meta["agent"]:
            raise ValueError("Сменился сертификат среды Recovery. Проверьте ключ recovery-agent.key стенда")
        (candidate / "manifest.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="ascii")
        if (OUTPUT / "recovery.conf").exists():
            if (OUTPUT / "recovery.conf").read_bytes() != profile.read_bytes():
                raise ValueError("Сохраните изменённый dist/recovery/recovery.conf вне каталога результата")
            (candidate / "recovery.conf").write_bytes(profile.read_bytes())
        publish(candidate, OUTPUT)
        print("Проверенный комплект Recovery:", OUTPUT)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--distribution", default="dno-build")
    parser.add_argument("--mode", choices=("normal", "test", "update", "verify"), default="normal")
    args = parser.parse_args()
    build(args.distribution, args.mode)
