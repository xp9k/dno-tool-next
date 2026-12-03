"""Точка входа ядра, собранного Nuitka (packaging/build_core_nuitka.py): то же, что `python -m core`.

Ядро узнаёт сборку по `sys.frozen`, файлы данных ищет в `sys._MEIPASS`, а каталог программы
(`protocol.paths.program_dir`, служба, обновление) - по `sys.executable`. Nuitka их не задаёт:
файлы данных лежат рядом с этим файлом (каталог распаковки onefile), а `sys.executable` у onefile
указывает в каталог распаковки, а не на сам dno-core(.exe). Здесь они задаются до импорта ядра.

Nuitka при первом импорте `multiprocessing` и `anyio` (anyio грузится лениво, с первым запросом к API)
сам записывает в `sys.executable` `__compiled__.process_exe`: в Linux это dno-core.bin в каталоге
распаковки, и системный каталог данных (`<папка программы>/data`) после первого запроса указывал в /tmp.
Поэтому они импортируются здесь, раньше, чем задаётся `sys.executable`.
"""

import os
import sys
from pathlib import Path


def _load_executable_patches() -> None:
    """Импорт модулей, при загрузке которых Nuitka переписывает `sys.executable`."""
    for name in ("multiprocessing", "anyio"):
        try:
            __import__(name)
        except ImportError:
            pass


def _adopt_nuitka_layout(compiled) -> None:
    _load_executable_patches()
    sys.frozen = True
    sys._MEIPASS = str(Path(__file__).resolve().parent)
    executable = None
    if getattr(compiled, "onefile", False):
        bundle = Path(sys._MEIPASS)
        process = getattr(compiled, "process_exe", None)
        # Windows: загрузчик onefile выполняет программу в своём процессе, process_exe - сам файл.
        if process and bundle not in Path(process).resolve().parents:
            executable = process
        else:
            # Linux: программа - дочерний процесс из каталога распаковки; файл загрузчика - каталог,
            # где он лежит, и имя, под которым его запустили (ссылка /usr/bin/dno-core даёт то же имя).
            argv0 = getattr(compiled, "original_argv0", None) or sys.argv[0]
            executable = os.path.join(compiled.containing_dir, os.path.basename(argv0))
    if executable:
        sys.executable = str(Path(executable).resolve())
        sys._base_executable = sys.executable
    # Признаки загрузчика onefile не передаются процессам, которые запускает ядро: иначе другой
    # запуск dno-core принял бы себя за дочерний процесс этого загрузчика.
    for name in ("NUITKA_ONEFILE_PARENT", "NUITKA_ONEFILE_DIRECTORY", "NUITKA_ORIGINAL_ARGV0"):
        os.environ.pop(name, None)


_compiled = globals().get("__compiled__")
if _compiled is not None and getattr(_compiled, "standalone", False):
    _adopt_nuitka_layout(_compiled)
else:
    # Запуск из исходников (проверка самой точки входа): пакеты ищутся от корня репозитория.
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from core.__main__ import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
