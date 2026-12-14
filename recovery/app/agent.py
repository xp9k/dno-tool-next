"""Сеть и единый исполнитель Recovery для редактора разделов, образов и LiveOS."""

from __future__ import annotations

import base64
import ipaddress
import json
import os
import socket
import ssl
import subprocess
import threading
import time
from pathlib import Path
from typing import Any

import remote_clone as host
from journal import journal, record, step_record
from streams import STAGES, finish_image, image_stream, operation, transfer
from profile_efi import boot_request, load_profile

lock = threading.Lock()
# Запуск по запросу оператора (BootNext): ядро ведёт хост само. Иначе Recovery загружен вручную и
# пользуется ядром как хранилищем образов по своей инициативе.
automatic_boot = False
status = "Локальный режим"
active_dev = ""
address_mode = ""
shutdown = threading.Event()
connected = threading.Event()
# Запрос консоли к ядру (хранилище образов): ядро видит его в agent-status и отвечает store-reply.
request: dict[str, Any] | None = None
console = False
# Причина отказа ядра (core-refuse) и время отказа: повтор набора реже.
refusal = ""
refused_at = 0.0
replies: dict[str, dict[str, Any]] = {}
answered = threading.Condition()


def network(dev: str, cfg: dict[str, Any]) -> None:
    """Выбранный интерфейс должен существовать до применения конфигурации."""
    global active_dev, address_mode
    if dev not in interfaces().values():
        raise ValueError("Нет сетевой карты")
    cloned = cfg.get("cloned_mac")
    if cloned:
        host.run(["ip", "link", "set", dev, "down"])
        host.run(["ip", "link", "set", dev, "address", cloned])
    host.run(["ip", "link", "set", dev, "up"])
    if cfg.get("dhcp") or not cfg.get("address"):
        host.run(["udhcpc", "-i", dev, "-s", "/dhcp", "-q", "-n", "-t", "4"], timeout=25)
        active_dev, address_mode = dev, "DHCP"
        record(f"{dev}: получен адрес по DHCP")
        return
    address = ipaddress.IPv4Interface(f"{cfg['address']}/{cfg['prefix']}")
    gateway = ipaddress.IPv4Address(cfg["gateway"]) if cfg.get("gateway") else None
    servers = cfg.get("dns") or []
    dns = [ipaddress.IPv4Address(s) for s in (servers if isinstance(servers, list) else [servers])]
    host.run(["ip", "-4", "address", "flush", "dev", dev])
    host.run(["ip", "address", "add", str(address), "dev", dev])
    if gateway:
        host.run(["ip", "route", "replace", "default", "via", str(gateway), "dev", dev])
    if cfg.get("via"):
        peer = str(ipaddress.IPv4Address(cfg["peer"]))
        via = str(ipaddress.IPv4Address(cfg["via"]))
        host.run(["ip", "route", "replace", peer + "/32", "via", via, "dev", dev, "src", str(address.ip)])
    Path("/etc/resolv.conf").write_text("".join(f"nameserver {s}\n" for s in dns))
    active_dev, address_mode = dev, "Статический IPv4"
    record(f"{dev}: {address}, шлюз {gateway or '-'}")


def interfaces() -> dict[str, str]:
    return {p.joinpath("address").read_text().strip(): p.name for p in Path("/sys/class/net").iterdir()
            if p.joinpath("device").exists()}


def execute(args: list[str], public_cert: str = "") -> dict[str, Any]:
    global refusal, refused_at
    command = args[0]
    if command == "lease":
        return host.lease(args[1], int(args[2]))
    if command == "unlease":
        return host.unlease(args[1])
    if command in ("cleanup", "cancel"):
        return {"cleanup": host.cleanup, "cancel": host.cancel}[command](args[1])
    if command == "agent-leave":
        if host.lease_holder():
            raise ValueError("Диск занят")
        shutdown.set()
        return {"scheduled": True}
    if command == "agent-status":
        return dict(host.agent_status(), screen_tls=True, screen_shared_x=True, image_stream=True, store=True,
                    request=request, console=console, install=True, manual=not automatic_boot)
    if command in ("inspect", "efi-inspect"):
        return {"inspect": host.inspect, "efi-inspect": host.efi_inspect}[command]()
    params = host.decode_arg(args[1])
    if command == "core-refuse":
        refusal = str(params.get("reason") or "Сервер не принял подключение")[:500]
        refused_at = time.monotonic()
        record("Сервер: " + refusal)
        return {"ok": True}
    if command == "store-reply":
        if not isinstance(params.get("id"), str):
            raise ValueError("Неверный ответ сервера")
        if params.get("done"):
            title = str(params.get("title") or "Операция с образом")
            record(f"{title}: " + ("готово" if params.get("ok") else params.get("error") or "ошибка"))
        with answered:
            replies[params["id"]] = params
            del_keys = list(replies)[:-20]
            for key in del_keys:
                replies.pop(key, None)
            answered.notify_all()
        return {"ok": True}
    if command in ("prepare", "undo", "finalize"):
        op = host.check_op(params["op"])
        if host.lease_holder() != op:
            raise ValueError("Операция не владеет блокировкой")
        if command == "finalize":
            try:
                return finish_image(op, params)
            finally:
                host.unlease(op)
        return {"prepare": host.prepare, "undo": host.undo}[command](params)
    if command == "live":
        import live
        live.prepare(params, public_cert)
        return {"scheduled": True, "stages": True}
    if command in ("part-apply", "efi-apply") and host.lease_holder() != params.get("op"):
        raise ValueError("Операция не владеет блокировкой")
    return {"part-apply": host.part_apply, "efi-apply": host.efi_apply,
            "part-mount": host.part_mount, "part-unmount": host.part_unmount}[command](params)


def ask_core(kind: str, data: dict[str, Any], timeout: float = 120, cancel: Any = None) -> dict[str, Any]:
    """Запрос консоли к ядру. Ответ приходит командой store-reply с тем же номером."""
    global request
    if not connected.is_set():
        raise ValueError("Нет связи с сервером. Подключитесь (F3) и повторите")
    identifier = os.urandom(8).hex()
    with answered:
        request = dict(data, id=identifier, kind=kind)
    deadline = time.monotonic() + timeout
    try:
        return wait_reply(identifier, deadline, cancel)
    finally:
        with answered:
            if request and request.get("id") == identifier:
                request = None


def wait_reply(identifier: str, deadline: float, cancel: Any = None) -> dict[str, Any]:
    with answered:
        while identifier not in replies:
            left = deadline - time.monotonic()
            if left <= 0:
                raise ValueError("Сервер не ответил. Проверьте связь")
            if cancel is not None and cancel():
                raise ValueError("Отменено")
            answered.wait(min(left, 0.5))
        reply = replies.pop(identifier)
    if reply.get("error"):
        raise ValueError(reply["error"])
    return reply


def tls_context(cert: str, listen: bool = False) -> ssl.SSLContext:
    """Доверяем только сертификату ядра из recovery.conf. Адрес задаёт маршрут, а не ключ."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER if listen else ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.check_hostname = False
    context.verify_mode = ssl.CERT_REQUIRED
    context.load_verify_locations(cadata=base64.b64decode(cert, validate=True))
    context.load_cert_chain("/agent.pem")
    return context


def open_channel(cfg: dict[str, Any], cancel: threading.Event, deadline: float) -> socket.socket:
    """Прямой вход только от адреса из профиля. F3 меняет направление TCP."""
    if not cfg.get("listen"):
        return socket.create_connection((cfg["peer"], cfg["port"]), timeout=8)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((cfg["peer"], cfg["port"]))
        address = route.getsockname()[0]
    with socket.create_server((address, cfg["port"]), backlog=3) as server:
        server.settimeout(0.5)
        while not cancel.is_set() and not shutdown.is_set() and time.monotonic() < deadline:
            try:
                raw, peer = server.accept()
            except socket.timeout:
                continue
            if peer[0] == cfg["peer"]:
                raw.settimeout(8)
                return raw
            raw.close()
    raise TimeoutError("Ожидание подключения завершено")


def connect(cfg: dict[str, Any], automatic: bool, cancel: threading.Event) -> None:
    """Взаимная проверка TLS до первой команды, повторная доставка результата при обрыве."""
    global status
    try:
        context = tls_context(cfg["public_key_cert"], bool(cfg.get("listen")))
    except (OSError, KeyError, ValueError) as error:
        status = "Ошибка ключей Recovery"
        record(status + ": " + str(error))
        return
    last = time.monotonic()
    previous: dict[str, Any] = {}
    # Набор ядра по профилю (ручной запуск, F3): повторяется, пока ядро не ответит. quiet - второй канал
    # (приём прямого подключения ядра рядом с набором): строку состояния он меняет только на связи.
    persistent = bool(cfg.get("persistent"))
    quiet = bool(cfg.get("quiet"))
    attempts = 0
    mine = False
    where = f"{cfg['peer']}:{cfg['port']}"
    while not shutdown.is_set() and not cancel.is_set():
        try:
            deadline = max(last + 1800, time.monotonic() + 1) if automatic else float("inf")
            with open_channel(cfg, cancel, deadline) as raw, \
                    context.wrap_socket(raw, server_side=bool(cfg.get("listen"))) as sock, sock.makefile("rb") as reader:
                if cancel.is_set():
                    return
                while not shutdown.is_set() and not cancel.is_set():
                    line = reader.readline(16 * 1024 * 1024)
                    if not line:
                        raise ConnectionError()
                    message = json.loads(line)
                    identifier, args = message["id"], message["args"]
                    # После первого запроса ядро проверяет состояние каждую минуту.
                    sock.settimeout(150)
                    if not mine and args[0] != "core-refuse":
                        mine = True
                        attempts = 0
                        connected.set()
                        status = "Сервер на связи: " + cfg["peer"]
                        record("Сервер на связи: " + where)
                    last = time.monotonic()
                    if previous.get("id") != identifier:
                        previous = {"id": identifier}
                        action = {"inspect": "Чтение разметки", "efi-inspect": "Чтение UEFI",
                                  "part-apply": "Изменение разделов", "efi-apply": "Изменение UEFI",
                                  "part-mount": "Подключение раздела", "part-unmount": "Отключение раздела",
                                  "live": "Запуск установщика", "agent-leave": "Перезагрузка",
                                  "prepare": "Подготовка разделов", "receive": "Приём образа",
                                  "send": "Передача образа", "finalize": "Завершение операции"}.get(args[0])
                        if args[0] in STAGES:
                            operation["stage"] = STAGES[args[0]]
                        if action:
                            status = "Сервер: " + action
                            record(status)

                        def step(index: int, state: str, text: str = "") -> None:
                            step_record(index, state, text)
                            try:
                                sock.sendall(json.dumps(dict(id=identifier, step=[index, state, text])).encode() + b"\n")
                            except OSError:
                                pass

                        try:
                            with lock:
                                if cancel.is_set():
                                    return
                                host.step_mark = step
                                if args[0] in ("send", "receive"):
                                    previous["result"] = image_stream(args, sock, reader)
                                else:
                                    previous["result"] = execute(args, cfg["public_key_cert"])
                        except Exception as error:
                            previous["error"] = str(error)
                            record(str(error))
                        finally:
                            host.step_mark = step_record
                    if mine:
                        status = "Сервер на связи: " + cfg["peer"]
                    last = time.monotonic()
                    sock.sendall(json.dumps(previous).encode() + b"\n")
        except (OSError, ValueError, KeyError) as error:
            if mine:
                connected.clear()
                mine = False
            if cancel.is_set():
                return
            refused = refused_at and time.monotonic() - refused_at < 10
            attempts += 1
            delay = 1 if cfg.get("listen") else 30 if refused else 5 if attempts <= 6 else 15
            if not quiet:
                if refused:
                    status = "Сервер не принял: " + refusal
                elif persistent:
                    status = f"Нет связи с сервером {where}, повтор через {delay} с"
                else:
                    status = "Нет связи. Повтор или F3"
            # Повторы набора не засоряют журнал: пишется первая ошибка и каждая двадцатая.
            if not quiet and (attempts == 1 or attempts % 20 == 0 or refused):
                record(f"Нет связи с сервером {where}: {error}" if persistent else "Нет связи. Повтор или F3: " + str(error))
            if not automatic and not previous and not cfg.get("listen") and not persistent:
                # После ошибки первого ввода можно снова вызвать F3 без перезагрузки.
                status = "Нет связи. F4 журнал, F3 повтор"
                return
            if automatic and time.monotonic() - last > 1800 and not lock.locked() and not host.lease_holder():
                shutdown.set()
                break
            cancel.wait(delay)
    if shutdown.is_set():
        time.sleep(2)
        os.sync()
        subprocess.run(["reboot", "-f"], check=True)


def start(cfg: dict[str, Any], automatic: bool = False, *, cancel: threading.Event) -> threading.Thread:
    global status
    if not cfg.get("quiet"):
        status = ("Ожидание сервера " if cfg.get("listen") else "Подключение к серверу ") + f"{cfg['peer']}:{cfg['port']}"
        connected.clear()
    worker = threading.Thread(target=connect, args=(cfg, automatic, cancel), daemon=True)
    worker.start()
    return worker
