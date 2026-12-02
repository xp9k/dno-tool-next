"""Запуск ядра: `python -m core [--port N] [--exit-when-idle SEC] [--import-from DIR]`."""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

from protocol import paths


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="core", description="Ядро dno-tool")
    parser.add_argument("--host", default="127.0.0.1", help="адрес прослушивания")
    parser.add_argument("--port", type=int, default=None, help="порт API (0 = любой)")
    parser.add_argument(
        "--exit-when-idle",
        type=float,
        default=None,
        metavar="SEC",
        help="завершиться, если клиентов нет SEC секунд (ядро, запущенное клиентом)",
    )
    parser.add_argument(
        "--import-from",
        type=Path,
        default=None,
        metavar="DIR",
        help="перенести в базу данные из каталога dno-tool (settings.json, hosts.json, commands.json) "
        "или из базы другой копии программы и выйти (переносится только отсутствующее)",
    )
    parser.add_argument(
        "--owner-pid",
        type=int,
        default=None,
        metavar="PID",
        help="ядро программы: завершиться вместе с процессом PID (и другими подключившимися программами)",
    )
    parser.add_argument("--service", action="store_true",
                        help="работать службой (Windows SCM, systemd): системные данные, без простоя")
    parser.add_argument("--service-admin", choices=("install", "uninstall"), default=None,
                        help="служебный запуск с правами администратора: установить или удалить службу и выйти "
                        "(ядро запускает его через UAC/pkexec)")
    parser.add_argument("--service-autostart", choices=("0", "1"), default="1",
                        help="для --service-admin install: автозапуск службы")
    parser.add_argument(
        "--storage",
        choices=("user", "system"),
        default="",
        help="место хранения (по умолчанию - выбор пользователя, у администратора - системное)",
    )
    parser.add_argument("--log-level", default=None, choices=("DEBUG", "INFO", "WARNING", "ERROR"),
                        type=str.upper,
                        help="уровень файла журнала core.log (по умолчанию - раздел [log] config.conf, INFO)")
    args = parser.parse_args(argv)

    if args.service_admin:
        from core.service import manager

        return manager.admin_main(args.service_admin, args.service_autostart)

    from core import session_user as _session_user

    _session_user.share_bundle_dir()  # до сброса прав и потоков as_user
    from core.storage.location import resolve

    location = resolve(service=args.service, override=args.storage)
    base = location.base
    if not args.service and location.kind == "user":
        # Ядро с хранилищем пользователя, запущенное от root (pkexec, sudo): всё, что оно создаёт,
        # должно принадлежать пользователю сеанса. Сброс до блокировки, базы и журнала.
        from core import session_user

        session_user.drop_privileges()

    if args.import_from is not None:
        from core.migration import import_from

        # Отчёт читают и человек, и скрипты: в канал Windows иначе пишет в ANSI.
        for stream in (sys.stdout, sys.stderr):
            try:
                stream.reconfigure(encoding="utf-8", errors="replace")
            except (AttributeError, ValueError):
                pass

        from core.errors import CoreError

        try:
            report = import_from(args.import_from.expanduser(), base)
        except (OSError, CoreError) as exc:
            print(f"Перенос не выполнен: {getattr(exc, 'message', exc)}", file=sys.stderr)
            return 1
        for line in report:
            print(line)
        return 0

    from core.logging_setup import setup_logging
    from core.runtime import CoreRuntime

    setup_logging(base, args.log_level)
    if location.reason:
        import logging

        logging.getLogger("core").warning("%s: работа с пользовательскими данными", location.reason)
    runtime = CoreRuntime(
        base, host=args.host, port=args.port, exit_when_idle=None if args.service else args.exit_when_idle,
        storage_kind=location.kind, service=args.service, owner_pid=None if args.service else args.owner_pid,
    )
    if args.service:
        return _run_service(runtime)
    return runtime.run()


def _run_service(runtime) -> int:
    """Служба: под SCM в Windows, иначе обычный процесс с SIGTERM (systemd)."""
    if sys.platform == "win32":
        from core.service.windows import run_as_service

        code = run_as_service(runtime.run, runtime.request_shutdown)
        if code is not None:
            return code
    import signal

    def on_signal(_signum, _frame) -> None:
        runtime.request_shutdown()

    for name in ("SIGTERM", "SIGINT", "SIGHUP"):
        if hasattr(signal, name):
            try:
                signal.signal(getattr(signal, name), on_signal)
            except (ValueError, OSError):
                pass
    return runtime.run()


if __name__ == "__main__":
    sys.exit(main())
