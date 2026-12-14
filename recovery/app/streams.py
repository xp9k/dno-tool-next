"""Передача разделов и завершение восстановления."""

from __future__ import annotations

import os
import re
import socket
import ssl
import subprocess
import tempfile
from pathlib import Path
from typing import Any

import remote_clone as host

# Поток образа: байты текущего раздела по сети; при передаче на сервер part_done и part_total - объём
# прочитанных данных раздела (по отметкам хода скрипта).
transfer = {"done": 0, "active": False, "sending": False, "part_done": 0, "part_total": 0}
# Ход операции с образом для консоли: этап, раздел образа и уже переданные разделы.
operation: dict[str, Any] = {"stage": "", "key": "", "finished": []}
STAGES = {"lease": "check", "prepare": "prepare", "receive": "transfer", "send": "transfer", "finalize": "finalize"}
PROGRESS = re.compile(rb"DNOCLONE-PROGRESS\|(\d+)\|(\d+)\n")


def system_roots(cfg: dict[str, Any], params: dict[str, Any]) -> list[dict[str, Any] | None]:
    """Корни установленной ОС, по очереди, для правки fstab; None - корень из настроек Recovery как есть.

    Восстановленный корень (params["root"]) заменяет прежний: его UUID мог смениться (UUID раздела образа),
    а раздел в свободном месте - вообще новая система. Подтом btrfs - прежний, если корень заменён на месте,
    затем подтом по умолчанию и обычные имена подтома корня. Если корень не восстанавливался, но его раздел
    заменён другим (смена UUID), берётся новый UUID."""
    old = dict(cfg.get("root") or {})
    new = params.get("root") or {}
    if new.get("uuid"):
        fstype = new.get("fstype") or old.get("fstype") or ""
        base = {"uuid": str(new["uuid"]).lower(), "fstype": fstype}
        same = bool(old.get("uuid")) and str(new.get("old_uuid") or "").lower() == str(old["uuid"]).lower()
        subvols = [old.get("subvol")] if same and old.get("subvol") and fstype == "btrfs" else []
        subvols += ["", "root", "@"] if fstype == "btrfs" else [""]
        return [dict(base, subvol=s or "") for s in dict.fromkeys(subvols)]
    for item in params.get("replace") or []:
        if old.get("uuid") and item.get("uuid") and str(item.get("old_uuid") or "").lower() == str(old["uuid"]).lower():
            fstype = item.get("fstype") or old.get("fstype") or ""
            return [dict(old, uuid=str(item["uuid"]).lower(), fstype=fstype,
                         subvol=old.get("subvol") if fstype == old.get("fstype") else "")]
    return [None]


def fix_boot_refs(op: str, fix: dict[str, Any] | None) -> list[str]:
    """Прежние UUID заменённых разделов в настройках загрузчика непереносимых разделов EFI и /boot."""
    uuids = (fix or {}).get("uuids") or {}
    notes: list[str] = []
    for item in (fix or {}).get("devices") or [] if uuids else []:
        device, fstype = str(item.get("device") or ""), str(item.get("fstype") or "")
        if not device.startswith("/dev/") or not os.path.exists(device):
            continue
        safe = "".join(c if c.isalnum() else "_" for c in device)
        try:
            with host.TempMount(device, os.path.join(host.op_dir(op), "boot-" + safe), "rw", fstype) as path:
                if fstype == "vfat":
                    notes += host.fix_boot_configs(path, {"uuid": uuids})
                else:
                    notes += host.fix_system_boot(path, [], {"uuid": uuids})
        except (OSError, host.OpError) as error:
            notes.append(f"{device}: ссылки загрузчика на заменённые разделы не проверены ({error})")
    return notes


def finish_image(op: str, params: dict[str, Any]) -> dict[str, Any]:
    """Обновить точки установленной ОС без их подключения в initramfs."""
    warnings: list[str] = []
    if params.get("replace") or params.get("append") or params.get("swaps") or params.get("root"):
        cfg = host.agent_config() or {}
        opened = False
        for root in system_roots(cfg, params):
            with host.SystemFstab(write=True, root=root) as path:
                if not path or path == "/etc/fstab" or not os.path.isfile(path):
                    continue
                opened = True
                original = Path(path).read_text(encoding="utf-8")
                text, warnings = host.update_target_fstab(
                    original, params.get("replace", []), params.get("append", []), params.get("swaps", []))
                if text != original:
                    host.save_fstab(op, original, text, path=path)
            if root is not None and cfg:
                # Дальше в этом сеансе (редактор разделов, повторное восстановление) - новый корень.
                host.write_json(host.AGENT_CONFIG, dict(cfg, root=root))
            break
        if not opened:
            warnings.append("Не удалось открыть fstab установленной ОС. Проверьте UUID перед загрузкой")
    warnings += fix_boot_refs(op, params.get("boot_fix"))
    host.drop_backups(op)
    return {"warnings": warnings}


def image_stream(args: list[str], sock: ssl.SSLSocket, reader: Any) -> dict[str, Any]:
    """Блоки внутри текущего сеанса TLS. Нулевой размер завершает поток."""
    params = host.decode_arg(args[1])
    if host.lease_holder() != host.check_op(params["op"]):
        raise ValueError("Операция не владеет блокировкой")
    sending = args[0] == "send"
    operation["key"] = str(params.get("key") or "")
    transfer.update(done=0, active=True, sending=sending, part_done=0, part_total=0)
    with tempfile.TemporaryFile() as log, subprocess.Popen(
            ["/usr/bin/python3", "/remote_clone.py", *args], stdin=subprocess.PIPE if not sending else subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=log) as proc:
        try:
            sock.sendall(b'{"stream":true}\n')
            if sending:
                position = 0
                tail = b""
                while data := proc.stdout.read(256 * 1024):
                    # pread сохраняет позицию дочернего процесса в журнале.
                    marks = os.pread(log.fileno(), 65536, position)
                    position += len(marks)
                    sock.sendall(len(data).to_bytes(4, "big") + len(marks).to_bytes(4, "big") + marks + data)
                    transfer["done"] += len(data)
                    # Отметка может разорваться между чтениями: хвост прежней порции остаётся в разборе.
                    for done, total in PROGRESS.findall(tail + marks)[-1:]:
                        transfer.update(part_done=int(done), part_total=int(total))
                    tail = (tail + marks)[-80:]
                sock.sendall(bytes(4))
            else:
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
                proc.stdin.close()
                position = 0
            output = proc.stdout.read(1048576)
            code = proc.wait(timeout=600)
            log.seek(position)
            transfer["active"] = False
            if code == 0:
                operation["finished"].append(operation["key"])
            return {"code": code, "out": output.decode(errors="replace"),
                    "err": log.read(1048576).decode(errors="replace")}
        except BaseException:
            transfer["active"] = False
            if proc.poll() is None:
                proc.kill()
            # После ошибки поток больше нельзя читать как JSON.
            sock.shutdown(socket.SHUT_RDWR)
            raise
