#!/usr/bin/env python3
"""Агент хоста dno-tool: по такту ядра присылает признаки машины (имя, интерфейсы с MAC и адресами).

Только стандартная библиотека, Python 3.8. Работает службой systemd `dno-agent.service` от root.
Готовый файл собирает ядро (`core/agents/build_script.py`): строка EMBEDDED получает версию,
команды по сети агент не принимает.

Команды:
  dno-agent run                         - служба: отчёты по такту из ответа ядра;
  dno-agent enroll <ключ>               - регистрация ключом ручной установки (окно «Агенты хостов»);
  dno-agent enroll --ticket T --core A[,A] --port P --fingerprint F - регистрация мастером;
  dno-agent status                      - конфигурация (без токена) и последний ответ ядра;
  dno-agent once                        - один отчёт (проверка).

Файлы: /etc/dno-agent/agent.json (0600: адреса ядра, порт, отпечаток сертификата, agent_id,
токен), /etc/dno-agent/enroll.key (ключ ручной установки для массового развёртывания: служба
регистрируется им и удаляет его), /var/lib/dno-agent/state.json (последний ответ).
TLS: сертификат ядра проверяется сравнением SHA-256 с закреплённым до отправки данных.
"""

import base64
import hashlib
import http.client
import json
import os
import signal
import socket
import ssl
import subprocess
import sys
import time

EMBEDDED = {}  # dno-agent: embedded

PROTOCOL = 1
PREFIX = "/api/agent/v1"
ROOT = os.environ.get("DNO_AGENT_ROOT", "/")
DEFAULT_INTERVAL = 60
WAIT_ENROLL_SEC = 30
FORGOTTEN_SLEEP_SEC = 600
REJECTED_SLEEP_SEC = 3600
_stopping = False


def path(*parts):
    return os.path.join(ROOT, *parts)


def config_file():
    return path("etc", "dno-agent", "agent.json")


def enroll_key_file():
    return path("etc", "dno-agent", "enroll.key")


def state_file():
    return path("var", "lib", "dno-agent", "state.json")


def version():
    return str(EMBEDDED.get("version") or "dev")


def script_hash():
    return str(EMBEDDED.get("script_hash") or "")


def log(message):
    sys.stderr.write("dno-agent: " + message + "\n")
    sys.stderr.flush()


class AgentError(Exception):
    def __init__(self, message, status=0, retry=0, code=""):
        Exception.__init__(self, message)
        self.message = message
        self.status = status
        self.retry = retry
        self.code = code


# --- Файлы -------------------------------------------------------------------------

def read_json(name):
    try:
        with open(name, "r", encoding="utf-8") as handle:
            data = json.load(handle)
        return data if isinstance(data, dict) else None
    except (OSError, ValueError):
        return None


def write_json(name, data, mode=0o600):
    directory = os.path.dirname(name)
    os.makedirs(directory, mode=0o700, exist_ok=True)
    temp = name + ".tmp"
    fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, mode)
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        json.dump(data, handle, ensure_ascii=False, indent=2)
        handle.flush()
        os.fsync(handle.fileno())
    os.chmod(temp, mode)
    os.replace(temp, name)


def read_text(name, limit=4096):
    try:
        with open(name, "r", encoding="utf-8", errors="replace") as handle:
            return handle.read(limit).strip()
    except OSError:
        return ""


# --- Сведения о машине -------------------------------------------------------------

def run_command(args, timeout=20, stdin=b""):
    try:
        done = subprocess.run(args, input=stdin, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                              timeout=timeout, env=dict(os.environ, LC_ALL="C", LANG="C"))
        return done.returncode, done.stdout.decode("utf-8", "replace")
    except (OSError, subprocess.SubprocessError):
        return -1, ""



def interfaces():
    """Сетевые интерфейсы: [{name, mac, addresses}] без loopback."""
    code, out = run_command(["ip", "-j", "addr", "show"], timeout=10)
    items = []
    if code == 0:
        try:
            for item in json.loads(out or "[]"):
                name = str(item.get("ifname") or "")
                if not name or name == "lo":
                    continue
                addresses = [str(info.get("local")) for info in item.get("addr_info") or []
                             if info.get("local") and info.get("scope") != "host"]
                items.append({"name": name, "mac": str(item.get("address") or ""), "addresses": addresses})
            return items
        except (ValueError, AttributeError):
            items = []
    base = path("sys", "class", "net")
    try:
        names = sorted(os.listdir(base))
    except OSError:
        names = []
    for name in names:
        if name != "lo":
            items.append({"name": name, "mac": read_text(os.path.join(base, name, "address")), "addresses": []})
    return items


def identity(local_address=""):
    """Признаки машины для ядра; local_address - адрес этой машины в соединении с ядром."""
    nets = interfaces()
    route_mac = ""
    for item in nets:
        if local_address and local_address in item["addresses"]:
            route_mac = item["mac"]
    return {
        "machine_id": read_text(path("etc", "machine-id"), 64),
        "product_uuid": read_text(path("sys", "class", "dmi", "id", "product_uuid"), 64),
        "hostname": socket.gethostname(),
        "version": version(),
        "script_hash": script_hash(),
        "route_mac": route_mac,
        "interfaces": nets,
    }


# --- Связь с ядром -----------------------------------------------------------------

def _context():
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    return context


def exchange(config, method, route, build_body, token="", timeout=60):
    """Запрос к ядру по адресам из конфигурации по порядку; build_body(local_address) -> dict."""
    addresses = list(config.get("addresses") or [])
    port = int(config.get("port") or 0)
    fingerprint = str(config.get("fingerprint") or "").lower()
    if not addresses or not port or not fingerprint:
        raise AgentError("Конфигурация агента неполна")
    last = AgentError("Нет адресов ядра")
    for address in addresses:
        connection = http.client.HTTPSConnection(address, port, context=_context(), timeout=timeout)
        try:
            connection.connect()
            der = connection.sock.getpeercert(True) or b""
            if hashlib.sha256(der).hexdigest() != fingerprint:
                raise AgentError("Сертификат ядра на " + address + " не совпадает с закреплённым")
            local = connection.sock.getsockname()[0]
            body = json.dumps(build_body(local), ensure_ascii=False).encode("utf-8") if build_body else None
            headers = {"Content-Type": "application/json", "User-Agent": "dno-agent/" + version()}
            if token:
                headers["Authorization"] = "Agent " + token
            connection.request(method, PREFIX + route, body=body, headers=headers)
            response = connection.getresponse()
            raw = response.read(1024 * 1024)
            try:
                data = json.loads(raw.decode("utf-8") or "{}")
            except ValueError:
                data = {}
            if response.status != 200:
                error = data.get("error") if isinstance(data, dict) else None
                message = error.get("message") if isinstance(error, dict) else ""
                retry = int(response.getheader("Retry-After") or 0)
                raise AgentError(message or ("HTTP " + str(response.status)), response.status, retry,
                                 error.get("code", "") if isinstance(error, dict) else "")
            if address != addresses[0]:
                # Рабочий адрес - первым: следующий отчёт не ждёт недоступные.
                config["addresses"] = [address] + [item for item in addresses if item != address]
                write_json(config_file(), config)
            return data
        except AgentError as error:
            if error.status:
                raise
            last = error
        except (OSError, ssl.SSLError, http.client.HTTPException) as error:
            last = AgentError(address + ": " + (str(error) or type(error).__name__))
        finally:
            connection.close()
    raise last


def enroll(core):
    """Регистрация: core - {addresses, port, fingerprint, ticket | enroll_secret}; пишет agent.json."""
    config = {"addresses": core["addresses"], "port": core["port"], "fingerprint": core["fingerprint"]}
    request = {}
    if core.get("ticket"):
        request["ticket"] = core["ticket"]
    else:
        request["enroll_secret"] = core.get("enroll_secret") or ""

    def body(local):
        return dict(request, identity=identity(local), protocol=PROTOCOL)

    answer = exchange(config, "POST", "/enroll", body)
    if not answer.get("agent_id") or not answer.get("token"):
        raise AgentError("Ядро не выдало идентификатор агента")
    config.update(agent_id=answer["agent_id"], token=answer["token"])
    write_json(config_file(), config)
    state = read_json(state_file()) or {}
    state.update(enrolled_at=time.time(), last_error="", config=answer.get("config") or {})
    write_json(state_file(), state, 0o644)
    return config


def parse_enroll_key(text):
    text = (text or "").strip()
    prefix = "dnoagent1."
    if not text.startswith(prefix):
        raise AgentError("Это не ключ регистрации агента")
    body = text[len(prefix):]
    try:
        data = json.loads(base64.urlsafe_b64decode(body + "=" * (-len(body) % 4)).decode("utf-8"))
        return {"addresses": [str(item) for item in data["a"]], "port": int(data["p"]),
                "fingerprint": str(data["f"]), "enroll_secret": str(data["s"])}
    except (ValueError, KeyError, TypeError):
        raise AgentError("Повреждён ключ регистрации агента")


def report_once(config, state):
    """Один отчёт: только признаки машины (имя, версия, интерфейсы с MAC и адресами); возвращает
    ответ ядра (переназначение копии уже записано в agent.json)."""
    seq = max(int(time.time() * 1000), int(state.get("seq") or 0) + 1)

    def body(local):
        return {"seq": seq, "identity": identity(local)}

    token = str(config.get("agent_id") or "") + ":" + str(config.get("token") or "")
    answer = exchange(config, "POST", "/report", body, token=token)
    state["seq"] = seq
    state["config"] = {"interval_sec": answer.get("interval_sec")}
    state["last_report"] = time.time()
    state["last_error"] = ""
    state["state"] = answer.get("state", "")
    reassign = answer.get("reassign")
    if isinstance(reassign, dict) and reassign.get("agent_id") and reassign.get("token"):
        log("ядро распознало копию машины: новая запись агента " + str(reassign["agent_id"]))
        config.update(agent_id=reassign["agent_id"], token=reassign["token"])
        write_json(config_file(), config)
    return answer


def _interval(state):
    value = (state.get("config") or {}).get("interval_sec")
    return int(value) if isinstance(value, int) and value > 0 else DEFAULT_INTERVAL


def _sleep(seconds):
    deadline = time.monotonic() + max(1, seconds)
    while not _stopping and time.monotonic() < deadline:
        time.sleep(min(1.0, deadline - time.monotonic()))


def _enroll_from_file():
    text = read_text(enroll_key_file(), 8192)
    if not text:
        return None
    config = enroll(parse_enroll_key(text))
    try:
        os.unlink(enroll_key_file())
    except OSError:
        pass
    log("агент зарегистрирован ключом из " + enroll_key_file() + ", ждёт одобрения оператором")
    return config


def run_forever():
    def stop(_signum, _frame):
        global _stopping
        _stopping = True

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    state = read_json(state_file()) or {}
    failures = 0
    while not _stopping:
        config = read_json(config_file())
        if not config or not config.get("token"):
            try:
                config = _enroll_from_file()
            except AgentError as error:
                log("регистрация не удалась: " + error.message)
                config = None
            if not config:
                _sleep(WAIT_ENROLL_SEC)
                continue
        try:
            report_once(config, state)
            failures = 0
            delay = _interval(state)
        except AgentError as error:
            state["last_error"] = error.message
            if error.status == 401:
                log("ядро не знает этого агента (" + error.message + ")")
                if os.path.exists(enroll_key_file()):
                    try:
                        os.unlink(config_file())
                    except OSError:
                        pass
                    delay = 1
                else:
                    delay = FORGOTTEN_SLEEP_SEC
            elif error.status == 403:
                log("агент отклонён оператором")
                delay = REJECTED_SLEEP_SEC
            elif error.status == 429:
                delay = error.retry or _interval(state)
            elif error.status == 409:
                delay = 1
            else:
                failures += 1
                delay = min(_interval(state), 5 * 2 ** min(failures, 6))
                log("отчёт не доставлен: " + error.message)
        try:
            write_json(state_file(), state, 0o644)
        except OSError:
            pass
        _sleep(delay)
    return 0


def _option(args, name):
    if name in args:
        index = args.index(name)
        if index + 1 < len(args):
            return args[index + 1]
    raise AgentError("Нужен параметр " + name)


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    command = args[0] if args else "run"
    try:
        if command == "run":
            return run_forever()
        if command == "enroll":
            if "--ticket" in args:
                core = {"ticket": _option(args, "--ticket"),
                        "addresses": [item for item in _option(args, "--core").split(",") if item],
                        "port": int(_option(args, "--port")), "fingerprint": _option(args, "--fingerprint")}
            elif len(args) > 1:
                core = parse_enroll_key(args[1])
            else:
                raise AgentError("Укажите ключ регистрации: dno-agent enroll <ключ>")
            config = enroll(core)
            print(json.dumps({"agent_id": config["agent_id"]}))
            return 0
        if command == "status":
            config = read_json(config_file()) or {}
            config.pop("token", None)
            print(json.dumps({"version": version(), "config": config, "state": read_json(state_file()) or {}},
                             ensure_ascii=False, indent=2))
            return 0 if config.get("agent_id") else 3
        if command == "once":
            config = read_json(config_file())
            if not config:
                raise AgentError("Агент не зарегистрирован")
            state = read_json(state_file()) or {}
            answer = report_once(config, state)
            write_json(state_file(), state, 0o644)
            print(json.dumps(answer, ensure_ascii=False))
            return 0
        if command in ("version", "--version"):
            print(version())
            return 0
        raise AgentError("Неизвестная команда: " + command)
    except AgentError as error:
        sys.stderr.write("dno-agent: " + error.message + "\n")
        return 2


if __name__ == "__main__":
    sys.exit(main())
