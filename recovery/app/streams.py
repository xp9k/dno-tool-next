"""Передача разделов и завершение восстановления."""

from __future__ import annotations

import os
import socket
import ssl
import subprocess
import tempfile
from pathlib import Path
from typing import Any

import remote_clone as host

# Приём потока образа: байты текущего потока (консоль показывает ход по объёму из ответа ядра).
transfer = {"done": 0, "active": False}


def finish_image(op: str, params: dict[str, Any]) -> dict[str, Any]:
    """Обновить точки установленной ОС без их подключения в initramfs."""
    warnings = []
    if params.get("replace") or params.get("append") or params.get("swaps"):
        system = host.SystemFstab(write=True)
        with system as path:
            if not path or path == "/etc/fstab" or not os.path.isfile(path):
                warnings.append("Не удалось открыть fstab установленной ОС. Проверьте UUID перед загрузкой")
            else:
                original = Path(path).read_text(encoding="utf-8")
                text, warnings = host.update_target_fstab(
                    original, params.get("replace", []), params.get("append", []), params.get("swaps", []))
                if text != original:
                    host.save_fstab(op, original, text, path=path)
    host.drop_backups(op)
    return {"warnings": warnings}


def image_stream(args: list[str], sock: ssl.SSLSocket, reader: Any) -> dict[str, Any]:
    """Блоки внутри текущего сеанса TLS. Нулевой размер завершает поток."""
    params = host.decode_arg(args[1])
    if host.lease_holder() != host.check_op(params["op"]):
        raise ValueError("Операция не владеет блокировкой")
    sending = args[0] == "send"
    with tempfile.TemporaryFile() as log, subprocess.Popen(
            ["/usr/bin/python3", "/remote_clone.py", *args], stdin=subprocess.PIPE if not sending else subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=log) as proc:
        try:
            sock.sendall(b'{"stream":true}\n')
            if sending:
                position = 0
                while data := proc.stdout.read(256 * 1024):
                    # pread сохраняет позицию дочернего процесса в журнале.
                    marks = os.pread(log.fileno(), 65536, position)
                    position += len(marks)
                    sock.sendall(len(data).to_bytes(4, "big") + len(marks).to_bytes(4, "big") + marks + data)
                sock.sendall(bytes(4))
            else:
                transfer.update(done=0, active=True)
                while True:
                    header = reader.read(4)
                    if len(header) != 4 or int.from_bytes(header, "big") > 1048576:
                        raise ConnectionError("Оборван поток образа")
                    size = int.from_bytes(header, "big")
                    if not size:
                        break
                    data = reader.read(size)
                    if len(data) != size:
                        raise ConnectionError("Неполный блок образа")
                    proc.stdin.write(data)
                    transfer["done"] += size
                transfer["active"] = False
                proc.stdin.close()
                position = 0
            output = proc.stdout.read(1048576)
            code = proc.wait(timeout=600)
            log.seek(position)
            return {"code": code, "out": output.decode(errors="replace"),
                    "err": log.read(1048576).decode(errors="replace")}
        except BaseException:
            transfer["active"] = False
            if proc.poll() is None:
                proc.kill()
            # После ошибки поток больше нельзя читать как JSON.
            sock.shutdown(socket.SHUT_RDWR)
            raise
