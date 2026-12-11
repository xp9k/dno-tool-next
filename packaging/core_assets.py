"""Подготовка внешних файлов для сборок PyInstaller и Nuitka."""

import hashlib
import shutil
from pathlib import Path

from core.agents import rpm
from core.setup import recovery_image
from core.setup.installers.kmsvnc import RPM
from core.setup.resources import asset_path, setup_assets


def prepare_agent(modules: Path) -> bytes:
    """Собрать RPM агента и передать компилятору только контрольную сумму."""
    data = rpm.build_package()
    digest = hashlib.sha256(data).hexdigest()
    (modules / "_agent_package.py").write_text(f'SHA256 = "{digest}"\n', encoding="ascii")
    return data


def stage_assets(output: Path, package: bytes) -> None:
    """Положить файлы установки рядом с готовым ядром."""
    assets = setup_assets(output)
    assets.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(asset_path(RPM.file_name), assets / RPM.file_name)
    image = assets / recovery_image.FILE_NAME
    shutil.copyfile(recovery_image.IMAGE, image)
    with image.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != recovery_image.SHA256:
            raise ValueError("Образ Recovery изменился во время сборки")
    (assets / rpm.file_name()).write_bytes(package)
    # PyInstaller onefile сохраняет каталог результата между сборками.
    for pattern in ("dno-agent-*.noarch.rpm", "kmsvnc-*.x86_64.rpm"):
        for old in assets.glob(pattern):
            if old.name not in (RPM.file_name, rpm.file_name()):
                old.unlink()
