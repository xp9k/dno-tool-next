"""Команда ssh для системного терминала («Открыть в терминале»).

Терминал запускает клиент: ему нужны готовая строка для cmd/Windows Terminal,
отдельные аргументы ssh и обёртка bash для эмуляторов Linux. Пароль в команду
не подставляется: его вводят в окне терминала.
"""

from __future__ import annotations

import os
import shlex

from core.commands.device import Device
from core.commands.env import config
from core.commands.executor_base import get_credentials, get_default_key_path
from core.services.ssh_keys import uses_core_store


def ssh_terminal_command(device: Device) -> dict[str, object]:
    """Строка ssh (Windows), её аргументы и обёртка bash (Linux).

    Ключ передаётся, только если это файл, который есть и загружается: ключ хранилища
    ядра (база) в `ssh -i` не передаётся, терминал идёт от имени пользователя с его
    ключами. Обёртка оставляет окно
    открытым при ошибке ssh (отказ соединения, неверный ключ): без неё окно
    исчезало бы через секунду без объяснений. Чистый выход из сеанса окно закрывает.
    """
    creds = get_credentials(device)
    port = device.port or config.app.ssh.port
    strict = "yes" if config.app.ssh.strict_host_checking else "no"
    key_path = get_default_key_path()
    use_key = bool(creds.private_key) and not uses_core_store() and os.path.exists(key_path)
    target = f"{creds.username}@{device.host}"
    command = f"ssh -o StrictHostKeyChecking={strict} -p {port} {target}"
    argv = ["ssh", "-o", f"StrictHostKeyChecking={strict}", "-p", str(port), target]
    if use_key:
        command += f' -i "{key_path}"'
        argv += ["-i", key_path]
    wrapper = (
        f"{shlex.join(argv)}; rc=$?; "
        'if [ $rc -ne 0 ]; then echo ""; '
        'echo "[dno-tool] SSH завершился с кодом $rc"; '
        'read -r -p "Нажмите Enter, чтобы закрыть окно..." _; fi'
    )
    return {"command": command, "argv": argv, "wrapper": wrapper}
