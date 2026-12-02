#!/usr/bin/env python3
"""Проверка, что бинарные файлы сборки запустятся на самой старой целевой системе.

  audit_elf.py <каталог> --glibc 2.33 [--client dno-tool --glibcxx 3.4.29 --cxxabi 1.3.13]

Для каждого ELF-файла находит наибольшую версию glibc среди требуемых символов (objdump -T)
и завершается с ошибкой, если она выше указанной (МОС 12 - glibc 2.33).
Для клиента (--client: имя файла) так же проверяются GLIBCXX и CXXABI из libstdc++: клиент
использует libstdc++ системы, и собранный слишком новым gcc он не запустится (МОС 12: gcc 11.4,
GLIBCXX_3.4.29, CXXABI_1.3.13). Ядро везёт свою libstdc++, ему эти пределы не нужны.
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path


def version_key(text: str) -> tuple[int, ...]:
    return tuple(int(part) for part in text.split("."))


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("root", type=Path)
    parser.add_argument("--glibc", required=True)
    parser.add_argument("--client", help="имя файла клиента, к которому применяются пределы libstdc++")
    parser.add_argument("--glibcxx")
    parser.add_argument("--cxxabi")
    args = parser.parse_args()
    limit = version_key(args.glibc)
    worst: dict[str, str] = {}
    checked = 0
    for path in sorted(args.root.rglob("*")):
        if path.is_symlink() or not path.is_file():
            continue
        with open(path, "rb") as stream:
            if stream.read(4) != b"\x7fELF":
                continue
        checked += 1
        output = subprocess.run(["objdump", "-T", str(path)], text=True, capture_output=True).stdout
        versions = [m.group(1) for m in re.finditer(r"\bGLIBC_(\d+(?:\.\d+)+)\b", output)]
        if versions:
            worst[str(path.relative_to(args.root))] = max(versions, key=version_key)
    failed = 0
    for path in sorted(args.root.rglob(args.client or "\0")) if args.client else []:
        output = subprocess.run(["objdump", "-T", str(path)], text=True, capture_output=True).stdout
        for prefix, bound in (("GLIBCXX", args.glibcxx), ("CXXABI", args.cxxabi)):
            if not bound:
                continue
            versions = [m.group(1) for m in re.finditer(rf"\b{prefix}_(\d+(?:\.\d+)+)\b", output)]
            highest = max(versions, key=version_key) if versions else "-"
            print(f"{path.name}: наибольшая {prefix} {highest}, допустимая {bound}")
            if versions and version_key(highest) > version_key(bound):
                print(f"  слишком новая {prefix}_{highest} у {path.name}: системная libstdc++ её не содержит", file=sys.stderr)
                failed = 1
    too_new = {name: version for name, version in worst.items() if version_key(version) > limit}
    highest = max(worst.values(), key=version_key) if worst else "-"
    print(f"Проверено ELF-файлов: {checked}, наибольшая версия glibc: {highest}, допустимая: {args.glibc}")
    for name, version in sorted(too_new.items()):
        print(f"  слишком новая glibc {version}: {name}", file=sys.stderr)
    return 1 if (too_new or failed) else 0


if __name__ == "__main__":
    sys.exit(main())
