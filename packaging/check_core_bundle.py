#!/usr/bin/env python3
"""Проверка собранного ядра и внешних файлов установки в assets/setup.

  python packaging/check_core_bundle.py <dno-core(.exe) или каталог onedir> [--portable | --installed]
  python packaging/check_core_bundle.py <каталог dno-core.dist> --nuitka-report <compilation-report.xml> [--app-dir <папка программы>]

Проверяет по самой сборке (не по исходникам). Ядро Nuitka: скомпилированные модули файлами не лежат,
поэтому модули берутся из отчёта компиляции, а файлы - из каталога dno-core.dist, упакованного в onefile.
Проверки:
  - RPM и EFI только в assets/setup рядом с ядром, SHA-256 образа Recovery и RPM kmsvnc,
    совпадение RPM агента с собранным заново из исходников;
  - модули всех установщиков мастера (x11vnc, kmsvnc, KRFB, Veyon, SSH, пакеты...) и шаблонов:
    установщики подключаются по строке, и забытый модуль даёт «Не удалось выполнить установщик»;
  - скрипты, которые ядро загружает на хосты (запись и трансляция GStreamer/FFmpeg, блокировка сеанса);
  - файлы веб-интерфейса;
  - с --portable/--installed: вариант сборки Windows (признак dno-portable внутри есть или его нет).
Завершается кодом 1 и перечнем недостающего.
"""

import argparse
import hashlib
import sys
import xml.etree.ElementTree as ElementTree
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from core.agents import rpm as agent_rpm  # noqa: E402
from core.setup import recovery_image  # noqa: E402
from core.setup.installers.kmsvnc import RPM  # noqa: E402
from core.setup.resources import setup_assets  # noqa: E402

DATA_FILES = [
    "core/hosts/remote_session_lock.py",
    "core/hosts/snapshots/remote_snapshots.py",
    "core/hosts/clone/remote_clone.py",
    "core/agents/remote_agent.py",
    "core/hosts/recording/remote_runtime.py",
    "core/hosts/recording/gst_rtsp_server.py",
    "core/web/static/login.html",
    "core/web/static/login.js",
    "core/web/static/index.html",
    "core/web/static/app.js",
    "core/web/static/vnc.html",
    "core/web/static/lib/novnc.bundle.min.js",
]


def check_assets(app: Path, names: set[str]) -> list[str]:
    """Проверить поставку и исключить дублирование файлов внутри ядра."""
    problems = [
        f"файл установки внутри ядра: {name}"
        for name in sorted(names)
        if name.lower().endswith((".rpm", ".efi"))
    ]
    assets = setup_assets(app)
    expected = {
        recovery_image.FILE_NAME: recovery_image.SHA256,
        RPM.file_name: RPM.sha256,
        agent_rpm.file_name(): hashlib.sha256(agent_rpm.build_package()).hexdigest(),
    }
    for name, digest in expected.items():
        path = assets / name
        if not path.is_file():
            problems.append(f"нет файла {path}")
            continue
        with path.open("rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
                problems.append(f"не совпала SHA-256 файла {path}")
    for path in sorted(assets.glob("*")):
        if path.name not in expected:
            problems.append(f"лишний файл в сборке: {path}")
    return problems


def source_modules(package: str) -> list[str]:
    """Модули пакета по исходникам: каждый должен попасть в сборку."""
    folder = ROOT / package.replace(".", "/")
    return sorted(f"{package}.{path.stem}" for path in folder.glob("*.py") if path.stem != "__init__")


def from_onefile(path: Path) -> tuple[set[str], set[str]]:
    from PyInstaller.archive.readers import CArchiveReader  # type: ignore[import-untyped]

    reader = CArchiveReader(str(path))
    modules: set[str] = set()
    names: set[str] = set()
    for name in reader.toc:
        normal = name.replace("\\", "/")
        names.add(normal)
        if name.endswith(".pyz"):
            modules.update(reader.open_embedded_archive(name).toc)
    return modules, names


def from_onedir(folder: Path) -> tuple[set[str], set[str]]:
    # В onedir архив PYZ остаётся в загрузчике, файлы лежат в dno-core-lib.
    binary = folder / ("dno-core.exe" if (folder / "dno-core.exe").is_file() else "dno-core")
    modules, names = from_onefile(binary)
    base = folder / "dno-core-lib"
    names.update(p.relative_to(base).as_posix() for p in base.rglob("*") if p.is_file())
    return modules, names


def from_nuitka(folder: Path, report: Path) -> tuple[set[str], set[str]]:
    names = {p.relative_to(folder).as_posix() for p in folder.rglob("*") if p.is_file()}
    modules = {node.get("name", "") for node in ElementTree.parse(report).getroot().iter("module")}
    return modules, names


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", type=Path)
    parser.add_argument("--nuitka-report", type=Path)
    parser.add_argument("--app-dir", type=Path)
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument("--portable", action="store_true")
    variant.add_argument("--installed", action="store_true")
    args = parser.parse_args()
    target = args.target
    app = target.parent
    if args.nuitka_report is not None:
        if not target.is_dir() or not args.nuitka_report.is_file():
            parser.error(f"Нет каталога {target} или отчёта {args.nuitka_report}")
        modules, names = from_nuitka(target, args.nuitka_report)
    elif target.is_dir():
        app = target
        modules, names = from_onedir(target)
    else:
        modules, names = from_onefile(target)
    problems = check_assets(args.app_dir or app, names)

    # Скрипты хостов загружаются как текст и в модулях не нужны (они в DATA_FILES).
    as_files = {name[:-3].replace("/", ".") for name in DATA_FILES if name.endswith(".py")}
    for package in ("core.setup.installers", "core.setup", "core.hosts.recording"):
        for module in source_modules(package):
            if module not in modules and module not in as_files:
                problems.append(f"нет модуля {module}")
    for needed in ("core.setup.templates", "core.setup.installers.x11vnc", "core.setup.installers.kmsvnc",
                   "_recovery_identity", "_agent_package"):
        if needed not in modules:
            problems.append(f"нет модуля {needed}")
    for name in DATA_FILES:
        if name not in names:
            problems.append(f"нет файла {name}")

    from protocol.paths import PORTABLE_BUILD_FLAG

    if args.portable and PORTABLE_BUILD_FLAG not in names:
        problems.append(f"нет признака переносной сборки {PORTABLE_BUILD_FLAG}")
    elif args.installed and PORTABLE_BUILD_FLAG in names:
        problems.append(f"лишний признак переносной сборки {PORTABLE_BUILD_FLAG} в установленной сборке")

    if problems:
        print("Ошибки состава сборки:", file=sys.stderr)
        for line in problems:
            print("  " + line, file=sys.stderr)
        return 1
    print(f"Состав сборки проверен: DNO Recovery, dno-agent, RPM {RPM.file_name}, модулей {len(modules)}, файлов хостов и веба {len(DATA_FILES)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
