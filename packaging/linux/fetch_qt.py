#!/usr/bin/env python3
"""Скачивает официальную сборку Qt 6 для Linux (gcc_64) и распаковывает её.

  fetch_qt.py <версия> <каталог назначения> [<каталог кэша>]

Результат: <назначение>/<версия>/gcc_64 (в нём include, lib, plugins). Архивы Qt плоские: их
содержимое и есть каталог gcc_64. Берутся только модули
клиента: qtbase (с ICU), qtsvg, qtdeclarative (Qt Quick для видео камер), qtwebsockets,
qtmultimedia и qtshadertools:
нужны для сборки клиента (заголовки, инструменты moc/rcc/uic и библиотеки для линковки), сам
пакет Qt не содержит.
Источник - master.qt.io: основной download.qt.io с рабочей машины недоступен, поэтому каждый
архив сверяется с файлом <архив>.sha1 рядом с ним (так проверяет и официальный установщик).
Распаковка - 7z (p7zip-full).
"""

import hashlib
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path

BASE = "https://master.qt.io/online/qtsdkrepository/linux_x64/desktop"
# Пакет репозитория -> части имени архивов, которые нужны.
WANTED = {
    "": ["icu-", "qtbase-", "qtsvg-", "qtdeclarative-"],
    "addons.qtwebsockets": ["qtwebsockets-"],
    "addons.qtmultimedia": ["qtmultimedia-"],
    # В Qt до 6.8 qtshadertools - обычный пакет, не addons.
    "addons.qtshadertools|qtshadertools": ["qtshadertools-"],
}


def get(url: str) -> bytes:
    with urllib.request.urlopen(url, timeout=120) as response:
        return response.read()


def listing(url: str) -> list[str]:
    html = get(url).decode("utf-8", "replace")
    return [name for name in re.findall(r'href="([^"?/][^"?]*/?)"', html) if not name.startswith("/")]


def main() -> int:
    version, destination = sys.argv[1], Path(sys.argv[2])
    cache = Path(sys.argv[3]) if len(sys.argv) > 3 else destination / "download"
    if not re.fullmatch(r"6\.\d+\.\d+", version):
        print(f"версия должна быть вида 6.x.y: {version}", file=sys.stderr)
        return 1
    short = version.replace(".", "")
    # Раскладка репозитория: qt6_<версия>/qt6_<версия>/ (6.8 и новее) или qt6_<версия>/ (6.6).
    root = ""
    packages: list[str] = []
    for candidate in (f"{BASE}/qt6_{short}/qt6_{short}/", f"{BASE}/qt6_{short}/"):
        try:
            packages = [name.rstrip("/") for name in listing(candidate) if name.endswith("/")]
        except urllib.error.HTTPError:
            continue
        if any(name.startswith(f"qt.qt6.{short}.") for name in packages):
            root = candidate
            break
    if not root:
        print(f"в репозитории нет Qt {version}", file=sys.stderr)
        return 1
    qt_root = destination / version / "gcc_64"
    if (qt_root / "lib" / "cmake" / "Qt6" / "Qt6Config.cmake").exists() and (destination / version / ".complete").exists():
        print(f"Qt {version} уже распакован: {qt_root}")
        return 0
    cache.mkdir(parents=True, exist_ok=True)
    destination.mkdir(parents=True, exist_ok=True)
    for suffix, parts in WANTED.items():
        # Пакеты называются qt.qt6.<версия>.[addons.<модуль>.][linux_]gcc_64.
        alternatives = [re.escape(option + ".") if option else "" for option in suffix.split("|")]
        pattern = re.compile(rf"^qt\.qt6\.{short}\.({'|'.join(alternatives)})(linux_)?gcc_64$")
        matches = [p for p in packages if pattern.match(p)]
        if len(matches) != 1:
            print(f"в репозитории Qt {version} нет пакета '{suffix or 'base'}': {matches}", file=sys.stderr)
            return 1
        package_url = f"{root}{matches[0]}/"
        archives = [name for name in listing(package_url) if name.endswith(".7z") and "meta" not in name]
        for part in parts:
            found = [name for name in archives if part in name]
            if len(found) != 1:
                print(f"в пакете {matches[0]} нет архива '{part}': {found}", file=sys.stderr)
                return 1
            name = found[0]
            path = cache / name
            expected = get(package_url + name + ".sha1").decode().split()[0].lower()
            if not path.exists() or hashlib.sha1(path.read_bytes()).hexdigest() != expected:
                print(f"загрузка {name}")
                path.write_bytes(get(package_url + name))
            actual = hashlib.sha1(path.read_bytes()).hexdigest()
            if actual != expected:
                print(f"SHA1 не совпал у {name}: {actual} вместо {expected}", file=sys.stderr)
                path.unlink()
                return 1
            # 7z 16.02 завершается кодом 2, пропуская симлинки на симлинки (libQt6X.so -> libQt6X.so.6):
            # они восстанавливаются ниже, остальные коды - ошибка. Архивы разных версий Qt устроены
            # по-разному (6.8 и новее - плоские, 6.6 - внутри <версия>/gcc_64), поэтому распаковка
            # идёт во временный каталог, а в gcc_64 копируется его содержимое.
            staging = destination / "staging"
            shutil.rmtree(staging, ignore_errors=True)
            result = subprocess.run(["7z", "x", "-y", f"-o{staging}", str(path)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if result.returncode not in (0, 2):
                print(f"7z не распаковал {name}: код {result.returncode}", file=sys.stderr)
                return 1
            content = staging / version / "gcc_64"
            if not content.is_dir():
                content = staging
            target = qt_root
            if part == "icu-" and not (content / "lib").is_dir():
                target = qt_root / "lib"
            target.mkdir(parents=True, exist_ok=True)
            shutil.copytree(content, target, symlinks=True, dirs_exist_ok=True)
            shutil.rmtree(staging, ignore_errors=True)
    # Ссылки для линковки: libX.so -> libX.so.N, если распаковщик их не создал.
    created = 0
    for file in sorted((qt_root / "lib").glob("lib*.so.[0-9]*")):
        stem = re.sub(r"\.so\..*$", ".so", file.name)
        link = file.with_name(stem)
        if not link.exists() and not link.is_symlink() and re.fullmatch(r"lib.*\.so\.\d+", file.name):
            link.symlink_to(file.name)
            created += 1
    if created:
        print(f"восстановлено симлинков: {created}")
    if not (qt_root / "lib" / "cmake" / "Qt6" / "Qt6Config.cmake").exists():
        print(f"после распаковки нет {qt_root}", file=sys.stderr)
        return 1
    (destination / version / ".complete").write_text("ok\n")
    print(f"Qt {version}: {qt_root}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
