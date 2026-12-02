"""Точка входа ядра: то же, что `python -m core`.

Собранное ядро (PyInstaller) запускается с неё; при запуске из исходников (служба
режима разработки) каталог репозитория добавляется в пути импорта, а
`--site-packages=<каталог>` - библиотеки виртуального окружения (служба Windows
запускает базовый интерпретатор, см. core.service.manager.service_command).
"""

import site
import sys
from pathlib import Path

if not getattr(sys, "frozen", False):
    sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
    for argument in list(sys.argv[1:]):
        if argument.startswith("--site-packages="):
            sys.argv.remove(argument)
            # Библиотеки окружения - раньше библиотек базового интерпретатора.
            before = list(sys.path)
            site.addsitedir(argument.split("=", 1)[1])
            added = [entry for entry in sys.path if entry not in before]
            sys.path[:] = [sys.path[0], *added, *[entry for entry in before[1:]]]

from core.__main__ import main  # noqa: E402

if __name__ == "__main__":
    sys.exit(main())
