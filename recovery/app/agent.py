"""Сеть и единый исполнитель Recovery для редактора разделов, образов и LiveOS."""

from __future__ import annotations

import base64
import contextlib
import errno
import ipaddress
import json
import os
import re
import socket
import ssl
import subprocess
import threading
import time
from pathlib import Path
from typing import Any, Iterator

import remote_clone as host
from journal import journal, record, step_record
from streams import STAGES, finish_image, image_stream, operation, transfer
from profile_efi import boot_request, load_profile

# Замок дисков: команды сервера и инструменты консоли по одному. Инструмент консоли держит его, пока открыт
# (console_tool), но на диски пишет только между нажатиями клавиш: пока консоль ждёт клавишу (key_wait),
# уйти из Recovery по команде сервера можно и с открытым инструментом (leave).
lock = threading.Lock()
console_state = threading.Lock()
tool_open = False
waiting_key = False
# Запуск по запросу оператора (BootNext): ядро ведёт хост само. Иначе Recovery загружен вручную и
# пользуется ядром как хранилищем образов по своей инициативе.
automatic_boot = False
status = "Локальный режим"
active_dev = ""
address_mode = ""
shutdown = threading.Event()
# Хотя бы один канал ядра на связи (набор ядра и приём прямого подключения считаются отдельно).
connected = threading.Event()
channels = 0
channels_lock = threading.Lock()
# Запрос консоли к ядру (хранилище образов): ядро видит его в agent-status и отвечает store-reply.
request: dict[str, Any] | None = None
console = False
# Причина отказа ядра (core-refuse) и время отказа: повтор набора реже.
refusal = ""
refused_at = 0.0
replies: dict[str, dict[str, Any]] = {}
answered = threading.Condition()
# Что ядро видит в agent-status. mode - вид загрузки (manual, operator, job; после ошибки задания -
# operator), activity - экран консоли (menu, locked, operator, job, install, images, disks, efi, grub, smart,
# network, cleanup), leaving - Recovery уходит (reboot, poweroff, iso), identity - признаки машины для
# сопоставления с хостом списка, profile - профиль загрузки (файлы на ESP).
mode = "manual"
activity = "menu"
leaving = ""
identity: dict[str, Any] = {}
profile: dict[str, Any] = {}
# Последний запрос ядра по любому каналу (набор ядра и прямое подключение): правило простоя считает от него.
last_contact = 0.0
# Каждый ответ agent-status: перед уходом Recovery ждёт, чтобы ядро увидело leaving.
polled = threading.Event()
# Команды, которые не дают отметок шагов: им не нужна подмена step_mark (её держит задание).
QUIET = ("agent-status", "job-log", "recovery-logs", "recovery-storage", "store-reply", "core-refuse", "inspect",
         "efi-inspect", "lease", "unlease", "cleanup", "cancel")
# Команды без замка дисков: состояние, ответы консоли и уход. Иначе открытый инструмент консоли выглядел бы для
# сервера потерей связи, а перезагрузка ждала бы, пока его закроют.
UNLOCKED = ("agent-status", "agent-leave", "agent-poweroff", "store-reply", "core-refuse", "job-log")
# Снятие блокировки и уборка после операции ждут замок сколько нужно, остальным команда отказывает через TOOL_WAIT.
PATIENT = ("unlease", "cleanup", "cancel")
TOOL_WAIT = 5.0
LEAVE_WAIT = 5.0
DEPARTURE = {"reboot": "Перезагрузка по запросу сервера", "poweroff": "Выключение по запросу сервера"}
# Перезагрузку после shutdown выполняет один из каналов ядра. stay - уйти не удалось, консоль работает дальше.
rebooting = threading.Lock()
stay = threading.Event()


def departure() -> str:
    """Что происходит после shutdown: строка журнала и экрана консоли."""
    return DEPARTURE.get(leaving, "Перезагрузка: 30 минут без связи с сервером и без операций")


def departing() -> bool:
    """Recovery уходит (перезагрузка или выключение вот-вот): новых действий с дисками не начинать."""
    return shutdown.is_set() and not stay.is_set()


@contextlib.contextmanager
def console_tool() -> Iterator[None]:
    """Замок дисков на время инструмента консоли."""
    global tool_open
    with lock:
        if departing():
            raise ValueError(departure())
        tool_open = True
        try:
            yield
        finally:
            tool_open = False


@contextlib.contextmanager
def key_wait() -> Iterator[None]:
    """Консоль ждёт клавишу: на диски она сейчас ничего не пишет."""
    global waiting_key
    with console_state:
        waiting_key = True
    try:
        yield
    finally:
        with console_state:
            waiting_key = False


@contextlib.contextmanager
def command_lock(command: str, cancel: threading.Event) -> Iterator[bool]:
    """Замок дисков на время команды сервера; False - канал закрыт или Recovery уходит, команда не нужна."""
    if command in UNLOCKED:
        yield not cancel.is_set()
        return
    deadline = time.monotonic() + TOOL_WAIT
    while not lock.acquire(timeout=0.2):
        if cancel.is_set() or departing():
            yield False
            return
        if tool_open and command not in PATIENT and time.monotonic() > deadline:
            raise ValueError("Диск занят: на консоли хоста открыт инструмент. Закройте его на экране хоста и повторите")
    try:
        yield not (cancel.is_set() or departing())
    finally:
        lock.release()


def leave(kind: str) -> dict[str, Any]:
    """Уход по команде сервера (reboot, poweroff) при любом виде загрузки и режиме консоли. Отказ только во время
    записи: идёт операция (lease), команда сервера или действие консоли, а не её ожидание клавиши."""
    global leaving
    deadline = time.monotonic() + LEAVE_WAIT
    while True:
        if host.lease_holder():
            raise ValueError("Диск занят: идёт операция с разделами. Дождитесь её окончания")
        held = lock.acquire(blocking=False)
        try:
            with console_state:
                if held or (tool_open and waiting_key):
                    leaving = kind
                    shutdown.set()
                    return {"scheduled": True}
        finally:
            if held:
                lock.release()
        if time.monotonic() > deadline:
            raise ValueError("Диск занят: на хосте идёт операция. Дождитесь её окончания и повторите")
        time.sleep(0.1)


def flush_log() -> None:
    """Журнал сеанса на ESP перед уходом (перезагрузка, выключение, ISO, сбой консоли): иначе пропадут
    строки после последней записи."""
    try:
        from profile_efi import flush_session_log

        if profile:
            flush_session_log(profile)
    except Exception:  # noqa: BLE001 - уход не зависит от журнала
        pass


def announce_leaving(kind: str, wait: float = 4) -> None:
    """Recovery уходит (перезагрузка, выключение, ISO): ядро на связи увидит это следующим опросом."""
    global leaving
    leaving = kind
    record({"reboot": "Перезагрузка", "poweroff": "Выключение", "iso": "Запуск ISO"}.get(kind, kind))
    if connected.is_set():
        polled.clear()
        polled.wait(wait)
    flush_log()


def note_result(title: str, command: str, result: Any) -> None:
    """Итог команды сервера в журнал: пояснения (notes, warnings) и ошибка потока образа (код и текст
    DNOCLONE-ERROR); сам ответ уходит серверу как прежде."""
    if not isinstance(result, dict):
        return
    for key in ("notes", "warnings"):
        items = result.get(key)
        for item in items if isinstance(items, list) else []:
            record(f"{title}: {item}")
    if command in ("send", "receive") and result.get("code"):
        err = str(result.get("err") or "").splitlines()
        reasons = [line[len(host.ERROR_MARK):] for line in err if line.startswith(host.ERROR_MARK)] or \
            [line for line in err if line.strip() and not line.startswith("DNOCLONE-")][-1:]
        record(f"{title}: ошибка, код {result['code']}" + (f": {reasons[-1]}" if reasons else ""))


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
        host.run(dhcp_command(dev, cfg), timeout=25)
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


def dhcp_command(dev: str, cfg: dict[str, Any]) -> list[str]:
    """udhcpc представляется серверу DHCP так же, как система: тот же идентификатор клиента (none - без него,
    как dhclient МОС; по умолчанию udhcpc шлёт 01 и MAC, и сервер выдавал Recovery новый адрес) и просьба
    о прежнем адресе."""
    command = ["udhcpc", "-i", dev, "-s", "/dhcp", "-q", "-n", "-t", "4"]
    client = str(cfg.get("client_id") or "")
    if client == "none":
        command.append("-C")
    elif re.fullmatch(r"(?:[0-9a-f]{2}){2,64}", client):
        command += ["-x", "0x3d:" + client]
    try:
        command += ["-r", str(ipaddress.IPv4Address(str(cfg.get("address") or "")))]
    except ValueError:
        pass
    return command


def link_error(error: BaseException) -> str:
    """Причина, по которой нет связи с сервером, коротко для строки состояния."""
    text = str(error)
    if isinstance(error, ssl.SSLCertVerificationError):
        if "valid" in text or "expired" in text:
            return "сертификат сервера не прошёл проверку срока: проверьте часы компьютера"
        return "у сервера другой ключ: Recovery установлен другой программой"
    if isinstance(error, ssl.SSLError):
        if "UNKNOWN_CA" in text or "DECRYPT_ERROR" in text:
            return "сервер не принял Recovery: установите Recovery с этого сервера"
        if "BAD_CERTIFICATE" in text or "CERTIFICATE_EXPIRED" in text:
            return "сервер отклонил сертификат Recovery: проверьте часы сервера"
        return "ошибка TLS"
    if isinstance(error, ConnectionRefusedError):
        return "порт закрыт: программа на сервере не запущена или приём Recovery выключен"
    if isinstance(error, (socket.timeout, TimeoutError)):
        return "сервер не отвечает: адрес, сеть или брандмауэр сервера"
    if isinstance(error, OSError) and error.errno in (errno.ENETUNREACH, errno.EHOSTUNREACH, errno.EADDRNOTAVAIL):
        return "нет маршрута к серверу: проверьте сеть (F2)"
    if isinstance(error, ConnectionError):
        return "соединение разорвано"
    return text or type(error).__name__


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
    if command in ("agent-leave", "agent-poweroff"):
        return leave("reboot" if command == "agent-leave" else "poweroff")
    if command == "agent-status":
        import job_runner

        job = job_runner.public() or (profile.get("interrupted") and dict(profile["interrupted"], state="interrupted",
                                                                           step=-1, text="", error="")) or {}
        polled.set()
        try:
            import screen

            console_screen = bool(screen.listening)
        except Exception:  # noqa: BLE001 - без экрана консоли состояние отдаётся как прежде
            console_screen = False
        # screen_port: экраны консоли и установщика на порту VNC хоста (профиль, параметр live).
        return dict(host.agent_status(), screen_tls=True, screen_shared_x=True, screen_port=True, image_stream=True,
                    store=True, cleanup=True, poweroff=True,
                    console_screen=console_screen,
                    request=request, console=console, install=True, manual=not automatic_boot, mode=mode,
                    activity=activity, leaving=leaving, job=job, identity=identity, jobs=1,
                    fast=bool(leaving or job.get("state") in ("checking", "running")))
    if command == "job-log":
        import job_runner

        return job_runner.log_since(int(host.decode_arg(args[1]).get("since") or 0) if len(args) > 1 else 0)
    if command == "recovery-logs":
        from profile_efi import read_logs

        params = host.decode_arg(args[1]) if len(args) > 1 else {}
        return read_logs(profile, str(params.get("name") or ""))
    if command == "recovery-storage":
        from storage import storage

        return storage(profile, host.decode_arg(args[1]))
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
        raise ValueError("Нет связи с сервером. Дождитесь подключения Recovery к серверу")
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


# X509_V_FLAG_NO_CHECK_TIME OpenSSL (в модуле ssl Python нет имени).
NO_CHECK_TIME = 0x200000
# Часы раньше этого времени (2024-01-01 UTC) заведомо неверны: консоль пишет об этом в журнал.
CLOCK_FLOOR = 1704067200


def clock_warning() -> str:
    """Предупреждение о сброшенных часах компьютера или пустая строка."""
    if time.time() >= CLOCK_FLOOR:
        return ""
    return ("Часы компьютера показывают %s: проверьте дату в BIOS (батарейка). Связи с сервером это не мешает"
            % time.strftime("%d.%m.%Y %H:%M", time.gmtime(time.time())))


def tls_context(cert: str, listen: bool = False) -> ssl.SSLContext:
    """Доверяем только сертификату ядра из recovery.conf. Адрес задаёт маршрут, а не ключ."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER if listen else ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.check_hostname = False
    context.verify_mode = ssl.CERT_REQUIRED
    context.load_verify_locations(cadata=base64.b64decode(cert, validate=True))
    # Доверие задаёт закреплённый сертификат, срок его действия не проверяется: часы компьютера бывают сброшены
    # (батарейка BIOS), и с датой раньше 2020 года проверка срока отвергала ядро («bad certificate»).
    context.verify_flags |= NO_CHECK_TIME
    context.load_cert_chain("/agent.pem")
    return context


def channel_state(up: bool) -> None:
    """Канал ядра появился или пропал: connected - пока на связи хотя бы один из них."""
    global channels
    with channels_lock:
        channels = max(0, channels + (1 if up else -1))
        if channels:
            connected.set()
        else:
            connected.clear()


def open_channel(cfg: dict[str, Any], cancel: threading.Event, deadline: float) -> socket.socket:
    """Прямой вход только от адреса из профиля."""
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
    """Один канал ядра (набор или приём прямого подключения); канал, ушедший со связью, снимается со счёта."""
    up = {"on": False}
    try:
        serve_channel(cfg, automatic, cancel, up)
    finally:
        if up["on"]:
            channel_state(False)


def serve_channel(cfg: dict[str, Any], automatic: bool, cancel: threading.Event, up: dict[str, bool]) -> None:
    """Взаимная проверка TLS до первой команды, повторная доставка результата при обрыве."""
    global status, last_contact
    try:
        context = tls_context(cfg["public_key_cert"], bool(cfg.get("listen")))
    except (OSError, KeyError, ValueError) as error:
        status = "Ошибка ключей Recovery"
        record(status + ": " + str(error))
        return
    last = time.monotonic()
    previous: dict[str, Any] = {}
    # Набор ядра по профилю (ручной запуск): повторяется, пока ядро не ответит. quiet - второй канал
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
                    last_contact = time.monotonic()
                    if not mine and args[0] != "core-refuse":
                        mine = up["on"] = True
                        attempts = 0
                        channel_state(True)
                        status = "Сервер на связи: " + cfg["peer"]
                        record("Сервер на связи: " + where)
                    last = time.monotonic()
                    if previous.get("id") != identifier:
                        previous = {"id": identifier}
                        action = {"inspect": "Чтение разметки", "efi-inspect": "Чтение UEFI",
                                  "part-apply": "Изменение разделов", "efi-apply": "Изменение UEFI",
                                  "part-mount": "Подключение раздела", "part-unmount": "Отключение раздела",
                                  "live": "Запуск установщика", "agent-leave": "Перезагрузка",
                                  "agent-poweroff": "Выключение",
                                  "prepare": "Подготовка разделов", "undo": "Возврат разделов",
                                  "receive": "Приём образа", "send": "Передача образа",
                                  "finalize": "Завершение операции"}.get(args[0])
                        title = "Сервер: " + (action or args[0])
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
                            with command_lock(args[0], cancel) as granted:
                                if not granted:
                                    return
                                if args[0] not in QUIET:
                                    host.step_mark = step
                                if args[0] in ("send", "receive"):
                                    previous["result"] = image_stream(args, sock, reader)
                                else:
                                    previous["result"] = execute(args, cfg["public_key_cert"])
                            if args[0] not in QUIET:
                                note_result(title, args[0], previous["result"])
                        except Exception as error:
                            previous["error"] = str(error)
                            record(f"{title}: {error}" if action else str(error))
                        finally:
                            if args[0] not in QUIET:
                                host.step_mark = step_record
                    if mine:
                        status = "Сервер на связи: " + cfg["peer"]
                    last = last_contact = time.monotonic()
                    sock.sendall(json.dumps(previous).encode() + b"\n")
        except (OSError, ValueError, KeyError) as error:
            if mine:
                mine = up["on"] = False
                channel_state(False)
            if cancel.is_set():
                return
            refused = refused_at and time.monotonic() - refused_at < 10
            attempts += 1
            delay = 1 if cfg.get("listen") else 30 if refused else 5 if attempts <= 6 else 15
            # Ядро работает через другой канал (например, само подключилось к Recovery): связь есть,
            # строка состояния и журнал о потере связи молчат.
            if connected.is_set() and not refused:
                cancel.wait(delay)
                continue
            if not quiet:
                if refused:
                    status = "Сервер не принял: " + refusal
                elif persistent:
                    status = f"Нет связи с сервером {where}: {link_error(error)}. Повтор через {delay} с"
                else:
                    status = f"Нет связи с сервером: {link_error(error)}. Повтор"
            # Повторы набора не засоряют журнал: пишется первая ошибка и каждая двадцатая.
            if not quiet and (attempts == 1 or attempts % 20 == 0 or refused):
                record(f"Нет связи с сервером {where}: {error}" if persistent else "Нет связи с сервером: " + str(error))
            if not automatic and not previous and not cfg.get("listen") and not persistent:
                status = "Нет связи. F4 журнал"
                return
            if automatic and time.monotonic() - max(last, last_contact) > 1800 and not lock.locked() \
                    and not host.lease_holder():
                shutdown.set()
                break
            cancel.wait(delay)
    if shutdown.is_set() and rebooting.acquire(blocking=False):
        record(departure())
        time.sleep(2)
        flush_log()
        os.sync()
        try:
            subprocess.run(["poweroff" if leaving == "poweroff" else "reboot", "-f"], check=True)
        except (OSError, subprocess.CalledProcessError) as error:
            record(f"{departure()}: не выполнено: {error}")
            stay.set()


def start(cfg: dict[str, Any], automatic: bool = False, *, cancel: threading.Event) -> threading.Thread:
    global status
    if not cfg.get("quiet"):
        status = ("Ожидание сервера " if cfg.get("listen") else "Подключение к серверу ") + f"{cfg['peer']}:{cfg['port']}"
    worker = threading.Thread(target=connect, args=(cfg, automatic, cancel), daemon=True)
    worker.start()
    return worker
