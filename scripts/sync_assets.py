"""Синхронизация ассетов клиента с dno-tool.

Копирует из dno-tool темы оформления (`assets/themes`), темы иконок (`assets/icons/*.zip`,
`themes.json`, `toolbar_overflow.svg`, `favicon.ico`, `icon.png`), пользовательские паки
(`assets/custom/*.zip`) музыку окна «О программе» (`assets/music/*.xm`) и русский перевод Qt (`qtbase_ru.qm` из PySide6) в `client/assets/`. Таблицу «ключ иконки -> файл» берёт из словаря
`_ICON_FILES` в `src/config/settings.py` dno-tool (разбор AST, код dno-tool не выполняется)
и пишет в `client/assets/icons/icon_files.json`.

Свои иконки программы (`OWN_ICONS`, например логотипы плееров) лежат в тех же zip тем, что и
иконки dno-tool: перед заменой архивов они читаются из прежних zip и дописываются в новые, а их
ключи - в `icon_files.json`.

Запуск: `.venv\\Scripts\\python scripts\\sync_assets.py [путь к dno-tool]`.
"""

from __future__ import annotations

import ast
import json
import shutil
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SOURCE = ROOT.parent / "dno-tool"
TARGET = ROOT / "client" / "assets"

# Свои иконки программы в zip тем: ключ -> файл.
OWN_ICONS = {
    "agent_jobs": "agent_jobs.svg",
    "efi_boot": "efi_boot.svg",
    "player_ffplay": "player_ffplay.svg",
    "player_vlc": "player_vlc.svg",
    "recovery": "recovery.svg",
    "snapshot": "snapshot.svg",
    "snapshot_create": "snapshot_create.svg",
    "snapshot_find": "snapshot_find.svg",
    "snapshot_restore": "snapshot_restore.svg",
    "user_folders": "user_folders.svg",
}


def read_own_icons(icons_dir: Path) -> dict[str, dict[str, bytes]]:
    """Свои иконки из прежних zip тем: тема -> {файл: байты}."""
    found: dict[str, dict[str, bytes]] = {}
    for path in sorted(icons_dir.glob("*.zip")):
        with zipfile.ZipFile(path) as archive:
            names = set(archive.namelist())
            found[path.stem] = {name: archive.read(name) for name in OWN_ICONS.values() if name in names}
    return found


def add_own_icons(path: Path, icons: dict[str, bytes]) -> None:
    """Дописать свои иконки в zip темы (заменяя одноимённые записи)."""
    if not icons:
        return
    tmp = path.with_suffix(".tmp")
    with zipfile.ZipFile(path) as src, zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as dst:
        for info in src.infolist():
            if info.filename not in icons:
                dst.writestr(info, src.read(info.filename))
        for name, data in icons.items():
            dst.writestr(name, data)
    with zipfile.ZipFile(tmp) as check:
        if check.testzip() is not None:
            raise SystemExit(f"Повреждён {tmp}")
    tmp.replace(path)


def icon_files(settings_py: Path) -> dict[str, str]:
    tree = ast.parse(settings_py.read_text(encoding="utf-8"))
    for node in ast.walk(tree):
        target = None
        if isinstance(node, ast.AnnAssign) and isinstance(node.target, ast.Name):
            target = node.target.id
        elif isinstance(node, ast.Assign) and len(node.targets) == 1 and isinstance(node.targets[0], ast.Name):
            target = node.targets[0].id
        if target == "_ICON_FILES" and node.value is not None:
            value = ast.literal_eval(node.value)
            if not isinstance(value, dict):
                break
            return {str(k): str(v) for k, v in value.items()}
    raise SystemExit("В settings.py dno-tool не найден словарь _ICON_FILES")


def main() -> int:
    source = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_SOURCE
    assets = source / "assets"
    if not assets.is_dir():
        print(f"Не найден каталог {assets}", file=sys.stderr)
        return 1

    themes_target = TARGET / "themes"
    if themes_target.exists():
        shutil.rmtree(themes_target)
    shutil.copytree(assets / "themes", themes_target)

    icons_target = TARGET / "icons"
    icons_target.mkdir(parents=True, exist_ok=True)
    own_icons = read_own_icons(icons_target)
    fallback_own = own_icons.get("flat", {})
    for old in icons_target.glob("*.zip"):
        old.unlink()
    copied = []
    for item in sorted((assets / "icons").iterdir()):
        if item.is_file() and (item.suffix == ".zip" or item.name in {
            "themes.json", "toolbar_overflow.svg", "favicon.ico", "icon.png", "icon.svg"
        }):
            shutil.copy2(item, icons_target / item.name)
            copied.append(item.name)
    for path in sorted(icons_target.glob("*.zip")):
        add_own_icons(path, own_icons.get(path.stem) or fallback_own)
    missing = [name for name in OWN_ICONS.values() if name not in fallback_own]
    if missing:
        print(f"Предупреждение: в прежнем flat.zip нет своих иконок: {', '.join(missing)}", file=sys.stderr)

    custom_target = TARGET / "custom"
    custom_target.mkdir(parents=True, exist_ok=True)
    for item in sorted((assets / "custom").glob("*.zip")):
        shutil.copy2(item, custom_target / item.name)
        copied.append(f"custom/{item.name}")

    # Музыка окна «О программе» (модули XM).
    music_target = TARGET / "music"
    music_target.mkdir(parents=True, exist_ok=True)
    for item in sorted((assets / "music").glob("*.xm")):
        shutil.copy2(item, music_target / item.name)
        copied.append(f"music/{item.name}")

    # Русский перевод стандартных элементов Qt: его берёт из PySide6 окружения dno-tool (Qt той же
    # версии, что у клиента); windeployqt запускается без переводов, в Qt для Windows их нет.
    translations_target = TARGET / "translations"
    translations_target.mkdir(parents=True, exist_ok=True)
    found = sorted(source.glob(".venv/**/PySide6/translations/qtbase_ru.qm"))
    if found:
        shutil.copy2(found[0], translations_target / "qtbase_ru.qm")
        copied.append("translations/qtbase_ru.qm")
    else:
        print("Предупреждение: qtbase_ru.qm не найден в .venv dno-tool, перевод Qt не обновлён", file=sys.stderr)

    mapping = icon_files(source / "src" / "config" / "settings.py")
    mapping.update(OWN_ICONS)
    (icons_target / "icon_files.json").write_text(
        json.dumps(mapping, ensure_ascii=False, indent=1, sort_keys=True), encoding="utf-8"
    )
    print(f"Темы: {len(list(themes_target.iterdir()))} элементов; файлы иконок: {len(copied)}; "
          f"ключей иконок: {len(mapping)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
