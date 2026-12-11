"""Готовый скрипт агента хоста и файлы его пакета.

Скрипт `remote_agent.py` получает в строке EMBEDDED версию программы; отпечаток готового текста
(`script_hash`) агент присылает в отчёте, и окно отмечает устаревшие агенты. Текст кладёт в пакет
RPM `dno-agent` `core/agents/rpm.py` и отдаёт `GET /agents/script`. Пакет ставит и мастер
настройки, и человек вручную: раскладка одна (/usr/lib/dno-agent, /usr/lib/systemd/system,
/usr/bin/dno-agent; конфигурация /etc/dno-agent, состояние /var/lib/dno-agent).
"""

from __future__ import annotations

import functools
import hashlib
import sys
from pathlib import Path

SOURCE = Path(__file__).with_name("remote_agent.py")
MARKER = "EMBEDDED = {}  # dno-agent: embedded"
PACKAGE = "dno-agent"
UNIT = "dno-agent.service"
PACKAGE_SCRIPT = "/usr/lib/dno-agent/dno-agent.py"
PACKAGE_UNIT = "/usr/lib/systemd/system/dno-agent.service"
PACKAGE_COMMAND = "/usr/bin/dno-agent"
CONFIG_DIR = "/etc/dno-agent"
STATE_DIR = "/var/lib/dno-agent"

UNIT_TEMPLATE = """[Unit]
Description=dno-tool host agent
Wants=network-online.target
After=network-online.target

[Service]
Type=simple
ExecStart=/usr/bin/python3 -I {script} run
Restart=always
RestartSec=10
Nice=10
IOSchedulingClass=idle

[Install]
WantedBy=multi-user.target
"""

UNINSTALL_SCRIPT = (
    "systemctl disable --now dno-agent.service >/dev/null 2>&1; "
    "if rpm -q dno-agent >/dev/null 2>&1; then rpm -e dno-agent || exit 1; fi; "
    f"rm -rf {CONFIG_DIR} {STATE_DIR}; systemctl daemon-reload; echo removed"
)


def unit_text(script: str = PACKAGE_SCRIPT) -> str:
    return UNIT_TEMPLATE.format(script=script)


def embedded() -> dict:
    from protocol import __version__

    return {"version": __version__}


@functools.lru_cache(maxsize=1)
def agent_script() -> str:
    """Текст агента для установки; отпечаток считается от текста без самого отпечатка."""
    source = SOURCE.read_text(encoding="utf-8")
    if source.count(MARKER) != 1:
        raise RuntimeError("Скрипт агента без строки EMBEDDED")
    values = embedded()
    draft = source.replace(MARKER, "EMBEDDED = " + repr(values))
    digest = hashlib.sha256(draft.encode("utf-8")).hexdigest()[:32]
    return source.replace(MARKER, "EMBEDDED = " + repr({**values, "script_hash": digest}))


def script_hash() -> str:
    text = agent_script()
    marker = "'script_hash': '"
    start = text.index(marker) + len(marker)
    return text[start:start + 32]


def main(argv: list[str]) -> int:
    """Записать готовый скрипт в файл (ручная установка без пакета)."""
    if len(argv) != 1:
        sys.stderr.write("Использование: python -m core.agents.build_script <файл>\n")
        return 2
    Path(argv[0]).write_text(agent_script(), encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
