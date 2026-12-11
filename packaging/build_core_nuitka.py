#!/usr/bin/env python3
"""Сборка ядра компилятором Nuitka: один файл dno-core(.exe), как у PyInstaller (packaging/dno-core.spec).

  python packaging/build_core_nuitka.py --output-dir <каталог> [--portable] [--jobs N] [--lto yes|no|auto]

Запускают scripts/build_win.ps1 -Core nuitka и scripts/build_rpm.sh (DNO_CORE_BUILDER=nuitka). Тот же состав,
что у spec: модули, которые грузятся по строке, файлы, которые ядро читает с диска, открытая часть
мастер-ключа нод и признак переносной сборки (--portable или DNO_PORTABLE=1). Точка входа -
packaging/dno_core_nuitka_entry.py (задаёт sys.frozen, sys._MEIPASS и sys.executable, как у PyInstaller).
Результат в каталоге:
  dno-core(.exe)              ядро одним файлом (onefile);
  assets/setup/               RPM и образ EFI рядом с ядром;
  dno-core.dist/              то, что упаковано в файл (по нему check_core_bundle.py --nuitka-report сверяет состав);
  compilation-report.xml      отчёт Nuitka: модули и файлы данных.
Нужны: Nuitka и zstandard (packaging/nuitka-requirements.txt) и компилятор C: в Windows MSVC
(Build Tools), иначе Nuitka сам скачивает MinGW или Zig; в Linux gcc и patchelf.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WINDOWS = sys.platform == "win32"

# Файлы, которые ядро читает с диска (не импортирует): пути внутри сборки повторяют пути в репозитории.
DATA_FILES = [
    "core/hosts/remote_session_lock.py",
    "core/hosts/snapshots/remote_snapshots.py",
    "core/hosts/clone/remote_clone.py",
    "core/agents/remote_agent.py",
    "core/hosts/recording/remote_runtime.py",
    "core/hosts/recording/gst_rtsp_server.py",
]
DATA_DIRS = [
    # Без интерфейса веб-сервера страница входа отвечает 404.
    "core/web/static",
]
# Модули, которые грузятся по строке: uvicorn - протоколы, мастер - установщики сервисов.
PACKAGES = ["uvicorn", "websockets", "core.setup.installers", "av"]
# Лишнее: графический интерфейс Python, средства разработки, необязательные зависимости.
EXCLUDES = [
    "tkinter", "unittest", "pydoc", "doctest", "setuptools", "pkg_resources", "pip", "pytest", "_pytest",
    # Pillow: нужны JPEG/PNG миниатюр; AVIF, управление цветом и Tk - нет.
    "PIL._avif", "PIL.AvifImagePlugin", "PIL._imagingcms", "PIL._imagingtk", "PIL.ImageTk", "PIL.ImageCms",
    # uvicorn[standard]: слежение за файлами нужно только режиму --reload.
    "watchfiles",
    # Необязательная зависимость paramiko (Match exec в ssh_config): импортирует unittest.mock при загрузке.
    # Nuitka обрывает процесс на таком импорте исключённого модуля, а paramiko ждёт ImportError и
    # работает без неё (так же ведёт себя сборка PyInstaller, где unittest исключён).
    "invoke",
]


def program_version() -> str:
    text = (ROOT / "protocol" / "__init__.py").read_text(encoding="utf-8")
    match = re.search(r'^__version__ = "([^"]+)"', text, re.M)
    if not match:
        raise SystemExit("Не найдена версия в protocol/__init__.py")
    return match.group(1)


def numeric_version(version: str) -> str:
    """Версия для ресурса exe Windows: четыре числа."""
    parts = [int(p) for p in re.findall(r"\d+", version)[:4]]
    return ".".join(str(p) for p in (parts + [0, 0, 0, 0])[:4])


def build_command(output: Path, portable: bool, jobs: int | None, lto: str) -> list[str]:
    name = "dno-core.exe" if WINDOWS else "dno-core"
    command = [
        sys.executable, "-m", "nuitka",
        "--mode=onefile",
        "--assume-yes-for-downloads",
        f"--output-dir={output}",
        f"--output-filename={name}",
        f"--report={output / 'compilation-report.xml'}",
        f"--lto={lto}",
        # Расширения (av и др.) берутся готовыми из колёс, а не компилируются из исходников заново.
        "--no-prefer-source-code",
        # Служба и программа останавливают ядро сигналом: загрузчик ждёт завершения ядра, а не 5 с.
        "--onefile-child-grace-time=30000",
        # Имя каталога распаковки с _MEI: ядро от root делает его читаемым после сброса прав
        # (core.session_user.share_bundle_dir узнаёт каталог по этому началу имени).
        "--onefile-tempdir-spec={TEMP}/_MEInuitka_{PID}_{TIME_US}_{RANDOM}",
    ]
    if jobs:
        command.append(f"--jobs={jobs}")
    command += [f"--include-package={package}" for package in PACKAGES]
    command += [f"--nofollow-import-to={module}" for module in EXCLUDES]
    for item in DATA_FILES:
        command.append(f"--include-data-files={ROOT / item}={item}")
    for item in DATA_DIRS:
        command.append(f"--include-data-dir={ROOT / item}={item}")
    # Открытая часть служебного мастер-ключа нод в git не хранится: есть файл - он в корне сборки.
    master_key = Path(os.environ.get("DNO_MASTER_KEY_FILE") or ROOT / "master-key.pub")
    if master_key.is_file():
        command.append(f"--include-data-files={master_key}=master-key.pub")
    if portable:
        # Вариант сборки: признак переносной копии лежит внутри ядра (protocol/paths.py portable_build).
        variant_dir = ROOT / "build" / "core-variant"
        variant_dir.mkdir(parents=True, exist_ok=True)
        flag = variant_dir / "dno-portable"
        flag.write_text("portable\n", encoding="ascii")
        command.append(f"--include-data-files={flag}=dno-portable")
    if WINDOWS:
        version = program_version()
        command += [
            "--windows-console-mode=force",
            "--include-windows-runtime-dlls=yes",
            f"--windows-icon-from-ico={ROOT / 'client' / 'assets' / 'icons' / 'favicon.ico'}",
            "--product-name=dno-tool",
            "--file-description=dno-tool core",
            f"--file-version={numeric_version(version)}",
            f"--product-version={numeric_version(version)}",
        ]
    command.append(str(ROOT / "packaging" / "dno_core_nuitka_entry.py"))
    return command


def rename_dist(output: Path) -> None:
    built = output / "dno_core_nuitka_entry.dist"
    target = output / "dno-core.dist"
    if built.is_dir():
        if target.exists():
            shutil.rmtree(target)
        built.rename(target)


def main() -> int:
    parser = argparse.ArgumentParser(description="Сборка ядра Nuitka (onefile)")
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--portable", action="store_true", default=os.environ.get("DNO_PORTABLE") == "1",
                        help="переносная сборка Windows (признак dno-portable внутри ядра)")
    parser.add_argument("--jobs", type=int, default=None, help="число параллельных компиляций C")
    parser.add_argument("--lto", choices=("yes", "no", "auto"), default="auto")
    parser.add_argument("--keep", action="store_true", help="не очищать каталог результата перед сборкой")
    args = parser.parse_args()

    output = args.output_dir.resolve()
    if output.exists() and not args.keep:
        # Прежний dno-core.dist иначе оставил бы в проверке состава файлы прошлой сборки.
        shutil.rmtree(output)
    output.mkdir(parents=True, exist_ok=True)
    command = build_command(output, args.portable, args.jobs, args.lto)
    # Пакеты core и protocol ищутся от корня репозитория (точка входа лежит в packaging/).
    env = dict(os.environ)
    sys.path.insert(0, str(ROOT))
    from core_assets import prepare_agent, stage_assets
    from core.setup.recovery_keys import stage_identity

    with tempfile.TemporaryDirectory(prefix="recovery-identity-") as directory:
        stage_identity(Path(directory))
        agent_rpm = prepare_agent(Path(directory))
        env["PYTHONPATH"] = os.pathsep.join(filter(None, [directory, str(ROOT), env.get("PYTHONPATH", "")]))
        command.insert(-1, "--include-module=_recovery_identity")
        command.insert(-1, "--include-module=_agent_package")
        print("Nuitka:", " ".join(command[3:]), flush=True)
        result = subprocess.run(command, cwd=ROOT, env=env)
    if result.returncode != 0:
        return result.returncode
    binary = output / ("dno-core.exe" if WINDOWS else "dno-core")
    if not binary.is_file():
        print(f"Nuitka не создал {binary}", file=sys.stderr)
        return 1
    # Nuitka называет каталог по точке входа: проверка состава ждёт dno-core.dist.
    rename_dist(output)
    stage_assets(output, agent_rpm)
    print(f"Ядро Nuitka: {binary} ({binary.stat().st_size / 1048576:.0f} МБ)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
