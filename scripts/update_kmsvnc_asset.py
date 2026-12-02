#!/usr/bin/env python3
"""Включает собранный RPM kmsvnc в программу.

  python scripts/update_kmsvnc_asset.py dist/kmsvnc/kmsvnc-0.0.6-15....rpm

Копирует пакет в core/setup/assets (прежние kmsvnc-*.rpm удаляются) и переписывает всё, что зависит
от него: имя, SHA-256 и версию в core/setup/installers/kmsvnc.py и KMSVNC_VERSION в
core/storage/settings.py. Дальше пакет попадает в ядро сам (datas в packaging/dno-core.spec), а
packaging/check_core_bundle.py при сборке сверяет имя и SHA-256 внутри готового файла.
"""

import hashlib
import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ASSETS = ROOT / "core" / "setup" / "assets"
INSTALLER = ROOT / "core" / "setup" / "installers" / "kmsvnc.py"
SETTINGS = ROOT / "core" / "storage" / "settings.py"
NAME = re.compile(r"^kmsvnc-(?P<ver>\d+(?:\.\d+)*)-(?P<rel>\d+\.\d{8}git[0-9a-f]+\.dno)\S*\.x86_64\.rpm$")


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    source = Path(sys.argv[1])
    match = NAME.match(source.name)
    if not source.is_file() or not match:
        print(f"Нужен собранный RPM kmsvnc-<версия>-<выпуск>.<дата>git<коммит>.dno*.x86_64.rpm: {source}", file=sys.stderr)
        return 1
    sha256 = hashlib.sha256(source.read_bytes()).hexdigest()
    evr = f"{match['ver']}-{match['rel']}"
    version = f"{match['ver']}-{match['rel'].split('.')[0]}"

    ASSETS.mkdir(parents=True, exist_ok=True)
    for old in ASSETS.glob("kmsvnc-*.rpm"):
        if old.name != source.name:
            old.unlink()
    shutil.copy2(source, ASSETS / source.name)

    text = INSTALLER.read_text(encoding="utf-8")
    text, count = re.subn(
        r'RPM = BundledRpm\(\n    file_name="[^"]+",\n    sha256="[0-9a-f]+",\n    evr="[^"]+",\n\)',
        f'RPM = BundledRpm(\n    file_name="{source.name}",\n    sha256="{sha256}",\n    evr="{evr}",\n)',
        text,
    )
    if count != 1:
        print(f"В {INSTALLER} не найден блок RPM = BundledRpm(...)", file=sys.stderr)
        return 1
    INSTALLER.write_text(text, encoding="utf-8", newline="\n")

    text = SETTINGS.read_text(encoding="utf-8")
    text, count = re.subn(r'KMSVNC_VERSION = "[^"]+"', f'KMSVNC_VERSION = "{version}"', text)
    if count != 1:
        print(f"В {SETTINGS} не найден KMSVNC_VERSION", file=sys.stderr)
        return 1
    SETTINGS.write_text(text, encoding="utf-8", newline="\n")
    print(f"kmsvnc {version}: {source.name}\nSHA-256 {sha256}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
