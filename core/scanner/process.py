"""Запуск системных утилит сканера (arp, ip neigh) с ограничением времени и вывода."""

from __future__ import annotations

import platform
import subprocess
import tempfile
import threading
import time
from dataclasses import dataclass

OUTPUT_LIMIT = 1024 * 1024


@dataclass(frozen=True)
class ProcessResult:
    """Вывод и причина остановки дочернего процесса после его завершения."""

    output: bytes
    returncode: int | None
    reason: str


def run_process(command: list[str], timeout: float, stop_event: threading.Event | None = None) -> ProcessResult:
    """Проверять срок без блокирующего чтения канала; дочерний процесс всегда дожидаться."""
    deadline = time.monotonic() + timeout
    event = stop_event or threading.Event()
    if event.is_set():
        return ProcessResult(b"", None, "cancelled")
    info = None
    if platform.system().lower() == "windows":
        info = subprocess.STARTUPINFO()
        info.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        info.wShowWindow = subprocess.SW_HIDE
    with tempfile.TemporaryDirectory(prefix="dno-scan-") as directory, open(directory + "/output", "w+b") as output:
        try:
            proc = subprocess.Popen(command, stdout=output, stderr=subprocess.STDOUT, startupinfo=info)
        except FileNotFoundError:
            return ProcessResult(b"", None, "missing_utility")
        except OSError as exc:
            return ProcessResult(str(exc).encode(), None, "launch_error")
        reason = "completed"
        try:
            while proc.poll() is None:
                if event.is_set():
                    reason = "cancelled"
                    break
                if time.monotonic() >= deadline:
                    reason = "timeout"
                    break
                # Вывод ограничен: ошибочная утилита не может писать бесконечно.
                if output.tell() > OUTPUT_LIMIT:
                    reason = "output_limit"
                    break
                event.wait(0.02)
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
        if reason == "completed" and output.tell() > OUTPUT_LIMIT:
            reason = "output_limit"
        output.seek(0)
        return ProcessResult(output.read(OUTPUT_LIMIT), proc.returncode, reason)


def decode_output(raw: bytes) -> str:
    """Числа в выводе - ASCII; имена декодируются с учётом платформы (OEM в Windows)."""
    return raw.decode("cp866" if platform.system().lower() == "windows" else "utf-8", errors="replace")
