#!/usr/bin/env python3
"""Проверка собранного ядра: всё, что нужно мастеру настройки и записи, лежит внутри.

  python packaging/check_core_bundle.py <dno-core(.exe) или каталог onedir> [--portable | --installed]
  python packaging/check_core_bundle.py <каталог dno-core.dist> --nuitka-report <compilation-report.xml> [--portable | --installed]

Проверяет по самой сборке (не по исходникам). Ядро Nuitka: скомпилированные модули файлами не лежат,
поэтому модули берутся из отчёта компиляции, а файлы - из каталога dno-core.dist, упакованного в onefile.
Проверки:
  - RPM kmsvnc из core/setup/assets: то же имя, что в установщике, и SHA-256 содержимого;
  - модули всех установщиков мастера (x11vnc, kmsvnc, KRFB, Veyon, SSH, пакеты...) и шаблонов:
    установщики подключаются по строке, и забытый модуль даёт «Не удалось выполнить установщик»;
  - скрипты, которые ядро загружает на хосты (запись и трансляция GStreamer/FFmpeg, блокировка сеанса);
  - файлы веб-интерфейса;
  - с --portable/--installed: вариант сборки Windows (признак dno-portable внутри есть или его нет).
Завершается кодом 1 и перечнем недостающего.
"""

import hashlib
import sys
import xml.etree.ElementTree as ElementTree
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

DATA_FILES = [
    "core/hosts/remote_session_lock.py",
    "core/hosts/snapshots/remote_snapshots.py",
    "core/hosts/clone/remote_clone.py",
    "core/hosts/recording/remote_runtime.py",
    "core/hosts/recording/gst_rtsp_server.py",
    "core/web/static/login.html",
    "core/web/static/login.js",
    "core/web/static/index.html",
    "core/web/static/app.js",
    "core/web/static/vnc.html",
    "core/web/static/lib/novnc.bundle.min.js",
]


def source_modules(package: str) -> list[str]:
    """Модули пакета по исходникам: каждый должен попасть в сборку."""
    folder = ROOT / package.replace(".", "/")
    return sorted(f"{package}.{path.stem}" for path in folder.glob("*.py") if path.stem != "__init__")


def from_onefile(path: Path) -> tuple[set[str], dict[str, bytes], set[str]]:
    from PyInstaller.archive.readers import CArchiveReader

    reader = CArchiveReader(str(path))
    modules: set[str] = set()
    names: set[str] = set()
    data: dict[str, bytes] = {}
    for name in reader.toc:
        normal = name.replace("\\", "/")
        names.add(normal)
        if name.endswith(".pyz"):
            modules.update(reader.open_embedded_archive(name).toc)
    for name in reader.toc:
        normal = name.replace("\\", "/")
        if normal.startswith("core/setup/assets/") and normal.endswith(".rpm"):
            data[normal] = reader.extract(name)
    return modules, data, names


def from_onedir(folder: Path) -> tuple[set[str], dict[str, bytes], set[str]]:
    candidates = [folder, *folder.glob("*")]
    base = next((c for c in candidates if (c / "core" / "web" / "static").is_dir()), folder)
    names = {p.relative_to(base).as_posix() for p in base.rglob("*") if p.is_file()}
    data = {n: (base / n).read_bytes() for n in names if n.startswith("core/setup/assets/") and n.endswith(".rpm")}
    modules: set[str] = set()
    pyz = next(iter(base.rglob("PYZ-00.pyz")), None)
    if pyz is not None:
        from PyInstaller.archive.readers import ZlibArchiveReader

        modules.update(ZlibArchiveReader(str(pyz)).toc)
    return modules, data, names


def from_nuitka(folder: Path, report: Path) -> tuple[set[str], dict[str, bytes], set[str]]:
    names = {p.relative_to(folder).as_posix() for p in folder.rglob("*") if p.is_file()}
    data = {n: (folder / n).read_bytes() for n in names if n.startswith("core/setup/assets/") and n.endswith(".rpm")}
    modules = {node.get("name", "") for node in ElementTree.parse(report).getroot().iter("module")}
    return modules, data, names


def main() -> int:
    args = sys.argv[1:]
    report = None
    if "--nuitka-report" in args:
        index = args.index("--nuitka-report")
        report = Path(args[index + 1])
        del args[index:index + 2]
    target = Path(args[0])
    variant = args[1] if len(args) > 1 else ""
    if report is not None:
        if not target.is_dir() or not report.is_file():
            print(f"Нет каталога {target} или отчёта {report}", file=sys.stderr)
            return 1
        modules, rpms, names = from_nuitka(target, report)
    else:
        modules, rpms, names = from_onedir(target) if target.is_dir() else from_onefile(target)
    problems: list[str] = []

    from core.setup.installers.kmsvnc import RPM

    wanted = "core/setup/assets/" + RPM.file_name
    if wanted not in rpms:
        problems.append(f"нет RPM kmsvnc {RPM.file_name} (в сборке: {sorted(rpms) or 'ни одного'})")
    elif hashlib.sha256(rpms[wanted]).hexdigest() != RPM.sha256:
        problems.append(f"SHA-256 RPM kmsvnc в сборке не совпадает с установщиком ({RPM.file_name})")
    for name in sorted(rpms):
        if name != wanted:
            problems.append(f"лишний пакет в core/setup/assets: {name}")

    # Скрипты хостов загружаются как текст и в модулях не нужны (они в DATA_FILES).
    as_files = {name[:-3].replace("/", ".") for name in DATA_FILES if name.endswith(".py")}
    for package in ("core.setup.installers", "core.setup", "core.hosts.recording"):
        for module in source_modules(package):
            if module not in modules and module not in as_files:
                problems.append(f"нет модуля {module}")
    for needed in ("core.setup.templates", "core.setup.installers.x11vnc", "core.setup.installers.kmsvnc"):
        if needed not in modules:
            problems.append(f"нет модуля {needed}")
    for name in DATA_FILES:
        if name not in names:
            problems.append(f"нет файла {name}")

    from protocol.paths import PORTABLE_BUILD_FLAG

    if variant == "--portable" and PORTABLE_BUILD_FLAG not in names:
        problems.append(f"нет признака переносной сборки {PORTABLE_BUILD_FLAG}")
    elif variant == "--installed" and PORTABLE_BUILD_FLAG in names:
        problems.append(f"лишний признак переносной сборки {PORTABLE_BUILD_FLAG} в установленной сборке")

    if problems:
        print("В собранном ядре не хватает:", file=sys.stderr)
        for line in problems:
            print("  " + line, file=sys.stderr)
        return 1
    print(f"Состав ядра проверен: RPM {RPM.file_name}, модулей {len(modules)}, файлов хостов и веба {len(DATA_FILES)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
