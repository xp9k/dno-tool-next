# -*- mode: python ; coding: utf-8 -*-
# Сборка ядра (PyInstaller): один spec для Windows и Linux.
#   pyinstaller --noconfirm --distpath <каталог> --workpath <каталог> packaging/dno-core.spec
#
# Результат - dno-core(.exe) с библиотеками внутри (onefile) и assets/setup рядом. При запуске он
# распаковывает себя во временный каталог (около 140 МБ; в Windows это +1-2 с к запуску).
# Переменные окружения:
#   DNO_CORE_ONEDIR=1    вместо одного файла - dno-core(.exe) и рядом каталог dno-core-lib (onedir):
#                        запуск быстрее, ничего не распаковывается; нужен, если служба Windows не
#                        запускается из onefile (диспетчер служб ждёт процесс, который запустил сам, а
#                        onefile запускает второй процесс-распаковщик).
#   DNO_MASTER_KEY_FILE  открытая часть мастер-ключа нод (по умолчанию master-key.pub в корне).
#   DNO_PORTABLE=1       переносная сборка Windows: внутри файл dno-portable (protocol/paths.py
#                        portable_build), системные данные в папке программы, а не в %ProgramData%.

import os
import sys
import tempfile
from pathlib import Path

from PyInstaller.utils.hooks import collect_submodules

ROOT = os.path.abspath(os.path.join(SPECPATH, ".."))
ONEFILE = os.environ.get("DNO_CORE_ONEDIR") != "1"
WINDOWS = sys.platform == "win32"


def source(*parts):
    return os.path.join(ROOT, *parts)


sys.path[:0] = [ROOT, SPECPATH]
from core_assets import prepare_agent, stage_assets  # noqa: E402
from core.setup.recovery_keys import stage_identity  # noqa: E402

identity = tempfile.TemporaryDirectory(prefix="recovery-identity-")
stage_identity(Path(identity.name))

agent_rpm = prepare_agent(Path(identity.name))


# Файлы, которые ядро читает с диска (не импортирует): пути внутри сборки повторяют
# пути в репозитории.
datas = [
    (source("core", "hosts", "remote_session_lock.py"), os.path.join("core", "hosts")),
    (source("core", "hosts", "snapshots", "remote_snapshots.py"), os.path.join("core", "hosts", "snapshots")),
    (source("core", "hosts", "clone", "remote_clone.py"), os.path.join("core", "hosts", "clone")),
    # Скрипт агента хоста: мастер и окно агентов отдают его готовым текстом (core/agents/build_script.py).
    (source("core", "agents", "remote_agent.py"), os.path.join("core", "agents")),
    (source("core", "hosts", "recording", "remote_runtime.py"), os.path.join("core", "hosts", "recording")),
    (source("core", "hosts", "recording", "gst_rtsp_server.py"), os.path.join("core", "hosts", "recording")),
    # Без интерфейса веб-сервера страница входа отвечает 404.
    (source("core", "web", "static"), os.path.join("core", "web", "static")),
]
# Открытая часть служебного мастер-ключа нод в git не хранится: есть файл - он в корне сборки.
master_key = os.environ.get("DNO_MASTER_KEY_FILE") or source("master-key.pub")
if os.path.isfile(master_key):
    datas.append((master_key, "."))
# Вариант сборки: признак переносной копии лежит внутри ядра, его нельзя добавить или убрать рядом с exe.
if os.environ.get("DNO_PORTABLE") == "1":
    variant_dir = source("build", "core-variant")
    os.makedirs(variant_dir, exist_ok=True)
    flag = os.path.join(variant_dir, "dno-portable")
    with open(flag, "w", encoding="ascii") as handle:
        handle.write("portable\n")
    datas.append((flag, "."))

# Модули, которые грузятся по строке: uvicorn - протоколы, мастер - установщики сервисов.
hiddenimports = (
    collect_submodules("uvicorn")
    + collect_submodules("websockets")
    + collect_submodules("core.setup.installers")
    + collect_submodules("av")
)

# Лишнее: ядру не нужны графический интерфейс Python, средства разработки и пакеты,
# которые попадают в сборку только как необязательные зависимости.
excludes = [
    "tkinter", "unittest", "pydoc", "doctest", "setuptools", "pkg_resources", "pip",
    # Pillow: нужны JPEG/PNG миниатюр; AVIF (7,5 МБ), управление цветом и Tk - нет.
    "PIL._avif", "PIL.AvifImagePlugin", "PIL._imagingcms", "PIL._imagingtk", "PIL.ImageTk", "PIL.ImageCms",
    # uvicorn[standard]: слежение за файлами нужно только режиму --reload.
    "watchfiles",
]

analysis = Analysis(
    [os.path.join(SPECPATH, "dno_core_entry.py")],
    pathex=[ROOT, identity.name],
    datas=datas,
    hiddenimports=hiddenimports + ["_recovery_identity", "_agent_package"],
    excludes=excludes,
    noarchive=False,
)
archive = PYZ(analysis.pure)
identity.cleanup()

icon = source("client", "assets", "icons", "favicon.ico") if WINDOWS else None

if ONEFILE:
    exe = EXE(
        archive, analysis.scripts, analysis.binaries, analysis.datas, [],
        name="dno-core", console=True, icon=icon, upx=False,
    )
else:
    exe = EXE(
        archive, analysis.scripts, [],
        exclude_binaries=True,
        name="dno-core", console=True, icon=icon, upx=False,
        contents_directory="dno-core-lib",
    )
    COLLECT(exe, analysis.binaries, analysis.datas, name="dno-core", upx=False)

# COLLECT очищает каталог onedir. Копируем только после сборки.
output = Path(DISTPATH) if ONEFILE else Path(DISTPATH) / "dno-core"
stage_assets(output, agent_rpm)
