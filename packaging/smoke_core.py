#!/usr/bin/env python3
"""Дымовая проверка собранного ядра: запуск, ответы API, остановка.

  python packaging/smoke_core.py <dno-core(.exe)>

Ядро запускается на временном каталоге данных (DNO_HOME и DNO_SYSTEM_HOME: переносная сборка
хранит данные в системном каталоге, без него она писала бы в папку программы; DNO_SSH_DIR), без сервера ноды и без
выхода в сеть за обновлениями. Проверяются /health, /system/info (каталог данных - временный),
подсветка (pygments) и сканер (диапазон адресов); затем
POST /system/shutdown и завершение процесса. При сбое ядро снимается вместе с дочерними процессами:
onefile (PyInstaller, Nuitka) - загрузчик и сам процесс ядра, без этого ядро оставалось работать и
держало файлы сборки. Нужна только стандартная библиотека.
Завершается кодом 1 с причиной.
"""

from __future__ import annotations

import base64
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

API = "/api/v1"


def request(url: str, token: str, method: str = "GET", body: dict | None = None, timeout: float = 30) -> dict:
    data = json.dumps(body).encode("utf-8") if body is not None else None
    req = urllib.request.Request(url, data=data, method=method, headers={
        "Authorization": f"Bearer {token}", "Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=timeout) as answer:
        text = answer.read().decode("utf-8")
    return json.loads(text) if text else {}


def wait_discovery(base: Path, proc: subprocess.Popen, timeout: float) -> dict:
    path = base / "core" / "core.json"
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"ядро завершилось с кодом {proc.returncode}")
        try:
            return json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            time.sleep(0.1)
    raise TimeoutError(f"ядро не записало {path} за {timeout:.0f} с")


def kill_tree(pid: int) -> None:
    """Снять процесс и его потомков (в Windows загрузчик onefile не передаёт kill процессу ядра)."""
    if os.name == "nt":
        subprocess.run(["taskkill", "/T", "/F", "/PID", str(pid)], capture_output=True, check=False)
    else:
        try:
            os.kill(pid, 9)
        except OSError:
            pass


def main() -> int:
    binary = Path(sys.argv[1]).resolve()
    base = Path(tempfile.mkdtemp(prefix="dno-smoke-"))
    log_path = base / "stderr.log"
    env = dict(os.environ, DNO_HOME=str(base / "home"), DNO_SSH_DIR=str(base / "ssh"),
               DNO_NO_NODE_SERVER="1", DNO_NO_RECOVERY_LISTENER="1", DNO_POLICY_DIR=str(base / "policy"),
               DNO_VEYON_KEYS_DIR=str(base / "veyon-keys"),
               DNO_UPDATE_API="http://127.0.0.1:9", DNO_UPDATE_FALLBACK="http://127.0.0.1:9/fallback")
    env["DNO_SYSTEM_HOME"] = str(base / "home")
    (base / "ssh").mkdir()
    started = time.monotonic()
    with open(log_path, "wb") as log:
        proc = subprocess.Popen([str(binary), "--port", "0", "--storage", "user", "--log-level", "WARNING"],
                                env=env, stdout=log, stderr=subprocess.STDOUT, cwd=base)
    ok = False
    core_pid = None
    try:
        info = wait_discovery(base / "home", proc, timeout=120)
        core_pid = info.get("pid")
        ready = time.monotonic() - started
        token = (base / "home" / "core" / "core.token").read_text(encoding="utf-8").strip()
        url = f"http://127.0.0.1:{info['port']}{API}"
        health = request(f"{url}/health", token)
        print(f"запуск {ready:.1f} с, версия {health.get('version')}, режим {health.get('mode')}")
        system = request(f"{url}/system/info", token)
        if Path(system["data_dir"]).resolve() != (base / "home").resolve():
            raise RuntimeError(f"каталог данных {system['data_dir']}, ожидался {base / 'home'}")
        # Ядро запущено из чужого рабочего каталога. Пакет должно найти рядом с exe.
        package = request(f"{url}/agents/package", token)
        path = binary.parent / "assets" / "setup" / package["file_name"]
        if base64.b64decode(package["data"], validate=True) != path.read_bytes():
            raise RuntimeError("ядро вернуло другой пакет агента")
        lines = request(f"{url}/text/highlight", token, "POST", {"language": "Python", "text": "def f():\n    return 1\n"})
        if not any(lines.get("lines") or []):
            raise RuntimeError("подсветка Python вернула пустой результат")
        print("подсветка: ok")
        scan = request(f"{url}/scanner/range?text=127.0.0.1", token)
        print(f"сканер: {json.dumps(scan, ensure_ascii=False)[:200]}")
        request(f"{url}/system/shutdown", token, "POST")
        proc.wait(timeout=30)
        print(f"остановка: код {proc.returncode}")
        ok = proc.returncode == 0
    except Exception as error:  # noqa: BLE001
        print(f"Сбой проверки ядра: {error}", file=sys.stderr)
    finally:
        if proc.poll() is None:
            kill_tree(proc.pid)
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=10)
        # Процесс ядра из файла обнаружения (у onefile это потомок загрузчика): мог пережить загрузчик.
        if not ok and core_pid and core_pid != proc.pid:
            kill_tree(int(core_pid))
        text = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
        if text.strip() and not ok:
            print("Вывод ядра:\n" + text[-6000:], file=sys.stderr)
        shutil.rmtree(base, ignore_errors=True)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
