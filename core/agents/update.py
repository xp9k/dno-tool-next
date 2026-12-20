"""Подписанный шаг обновления для уже установленных агентов (Python 3.8)."""

from __future__ import annotations

import hashlib

from core.agents.build_script import PACKAGE_SCRIPT
from core.agents.rpm import bundled_package

# Дочерняя служба переживает try-restart из %post. Обычный агент успевает
# отправить итог шага, но успех установки подтверждает только новый отчёт.
_INSTALL = r"""import shutil, subprocess, sys, time
from pathlib import Path

directory = Path(__file__).parent
try:
    time.sleep(5)
    seq = int(time.time() * 1000)
    if request("POST", lambda local: {"seq": seq, "output": "Установка RPM...\n"}).get("cancel"):
        sys.exit(0)
    result = subprocess.run(["rpm", "-U", "--replacepkgs", str(directory / "agent.rpm")],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        message = result.stdout.decode("utf-8", "replace")
        print(message, file=sys.stderr)
        body = {"seq": seq + 1, "output": message[-8192:],
                "done": True, "code": result.returncode, "error": "Ошибка установки RPM"}
        request("POST", lambda local: body)
finally:
    shutil.rmtree(directory)
"""

_TRANSPORT = """import runpy

agent = runpy.run_path({script!r})
config = agent["read_json"](agent["config_file"]())

def request(method, body=None):
    route = "/jobs/@JOB_ID@" + ("/package" if method == "GET" else "")
    return agent["exchange"](config, method, route, body,
                             token=config["agent_id"] + ":" + config["token"])
""".format(script=PACKAGE_SCRIPT)


def report_text(text: str) -> str:
    """Убрать эхо служебного шага v1 и штатное сообщение systemd, сохранив диагностику."""
    marker = "$ exec /usr/bin/python3 -I - <<'DNO_UPDATE'\n"
    if text.startswith(marker):
        _, end, output = text.partition("\nDNO_UPDATE\n")
        if end:
            text = "Загрузка пакета обновления…\n" + output
    return text.replace("Running as unit: dno-agent-update.service\n", "").replace(
        "Пакет проверен. Ожидание отчёта после установки.\n", "Контрольная сумма проверена.\n"
    )


def update_step() -> str:
    """SHA-256 входит в подписанный шаг. Токен остаётся в конфигурации хоста."""
    _, package = bundled_package()
    digest = hashlib.sha256(package).hexdigest()
    return f"""exec /usr/bin/python3 -I - <<'DNO_UPDATE'
{_TRANSPORT}
import base64, hashlib, shutil, subprocess, tempfile
from pathlib import Path

data = base64.b64decode(request("GET")["rpm"], validate=True)
if hashlib.sha256(data).hexdigest() != "{digest}":
    raise SystemExit("Не совпала SHA-256 пакета. Запустите обновление заново.")
directory = Path(tempfile.mkdtemp(prefix="dno-update-", dir="/run"))
try:
    (directory / "agent.rpm").write_bytes(data)
    installer = directory / "install.py"
    installer.write_text({(_TRANSPORT + _INSTALL)!r}, encoding="utf-8")
    subprocess.run(["systemd-run", "--quiet", "--collect", "--unit=dno-agent-update",
                    "/usr/bin/python3", "-I", str(installer)], check=True)
except Exception:
    shutil.rmtree(directory)
    raise
print("Контрольная сумма проверена.")
DNO_UPDATE"""
