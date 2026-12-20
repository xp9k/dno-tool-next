"""Агенты хостов: регистрация, отчёты, привязка к хостам и защита от дублей.

Регистрация (`enroll`): по одноразовому тикету мастера - агент сразу привязан к хосту, для
которого тикет выдан, с отметками `update_host` и `allow_jobs`; по секрету ключа ручной установки - агент ждёт одобрения. Без тикета или
секрета регистрации нет. Токен агента хранится хэшем.

Дубли:
1. Один хост - один агент (UNIQUE host_iid); привязка к занятому хосту - отказ HostTaken, с
   `replace` прежний агент уходит в «Ожидают».
2. Повторная установка не создаёт вторую запись: тикет ищет запись хоста, затем запись той же
   машины (product_uuid, без него - machine_id) и выдаёт ей новый токен; ключ ручной установки
   ищет запись той же машины.
3. Копия машины (клонирование копирует /etc/machine-id и конфиг агента): отчёт с верным токеном,
   но с признаками другой машины прежнюю запись не трогает - копия получает новую запись
   «Ожидает» и в ответе новые agent_id и токен.
4. Удаление хоста очищает ссылку (ON DELETE SET NULL): агент снова ждёт одобрения.
5. Номер отчёта (`seq`, время агента в мс) отбрасывает повторы и старые отчёты.

Запись хоста по отчёту - только при отметке привязки `update_host` (вкладка «Агент» свойств хоста,
включена при привязке тикетом, иначе выключена): адрес меняется, только если это IP, которого у
агента больше нет, новый адрес - адрес отправителя и он есть среди адресов агента (без NAT), и ни
у какого другого хоста этого адреса нет; имя DNS в адресе и подпись хоста не трогаются. MAC
заполняется, если пуст, и меняется на MAC интерфейса связи, если прежний агенту не принадлежит.

Агент присылает только признаки машины (имя, версия, интерфейсы с MAC и адресами). Время последней
связи держит память, в базу оно уходит пачкой раз в 30 с. Событие
`agents.changed {agent_ids}` - не чаще раза в секунду и только при смене состояния, привязки,
описания или связи (не на каждый отчёт).
"""

from __future__ import annotations

import base64
import hashlib
import hmac
import ipaddress
import json
import logging
import re
import threading
import time
import uuid
from dataclasses import dataclass, replace
from typing import Any, Callable

from core import secrets
from core.agents import tables
from core.agents.config import AgentsConfig, load_agents_config, merge_settings, public_settings, section_document
from core.context import CtxThread
from core.errors import CoreError, Invalid, NotFound, StorageError, Unauthorized

log = logging.getLogger(__name__)

CHANGED_EVENT = "agents.changed"
TICKET_TTL_SEC = 15 * 60
FLUSH_SEC = 30
# Агент с разрешением на задачи опрашивает ядро чаще: задание приходит в ответе на отчёт.
JOBS_POLL_SEC = 10
# Связь потеряна после стольких пропущенных отчётов.
OFFLINE_FACTOR = 3
ENROLL_KEY_PREFIX = "dnoagent1."
_MAC = re.compile(r"^([0-9a-f]{2}:){5}[0-9a-f]{2}$")
_ID = re.compile(r"^[0-9a-f]{32}$")
# Значения DMI, которые не отличают машины (заглушки прошивок).
JUNK_UUIDS = frozenset({
    "00000000-0000-0000-0000-000000000000", "ffffffff-ffff-ffff-ffff-ffffffffffff",
    "03000200-0400-0500-0006-000700080009", "00020003-0004-0005-0006-000700080009",
})
MAX_INTERFACES = 64


class HostTaken(CoreError):
    """У хоста уже есть агент."""

    code = "agent_host_taken"
    status = 409

    def __init__(self, message: str, agent_id: str) -> None:
        super().__init__(message)
        self.agent_id = agent_id

    def details(self) -> dict:
        return {"agent_id": self.agent_id}


class AgentRefused(CoreError):
    """Отказ агенту: отклонён (403) или отчёты слишком часто (429)."""

    code = "agent_refused"

    def __init__(self, message: str, status: int, retry_after: int = 0) -> None:
        super().__init__(message)
        self.status = status
        self.retry_after = retry_after

    def details(self) -> dict:
        return {"retry_after": self.retry_after} if self.retry_after else {}


@dataclass(frozen=True)
class Identity:
    machine_id: str = ""
    product_uuid: str = ""
    hostname: str = ""
    version: str = ""
    script_hash: str = ""
    route_mac: str = ""
    interfaces: tuple = ()


@dataclass
class _Live:
    last_seen: float = 0.0
    address: str = ""
    seq: int = 0
    online: bool = False
    dirty: bool = False


def _text(value: Any, limit: int = 255) -> str:
    if not isinstance(value, str):
        return ""
    value = "".join(char for char in value if char.isprintable()).strip()
    return value[:limit]


def normalize_mac(value: Any) -> str:
    text = _text(value, 32).lower().replace("-", ":")
    return text if _MAC.match(text) and text != "00:00:00:00:00:00" else ""


def normalize_address(value: Any) -> str:
    text = _text(value, 64)
    if "%" in text:
        text = text.split("%", 1)[0]
    try:
        address = ipaddress.ip_address(text)
    except ValueError:
        return ""
    if isinstance(address, ipaddress.IPv6Address) and address.ipv4_mapped is not None:
        address = address.ipv4_mapped
    return str(address)


def is_ip(value: Any) -> bool:
    return bool(normalize_address(value))


def parse_identity(raw: Any) -> Identity:
    """Признаки машины из запроса агента (лишнее и неверное отбрасывается)."""
    if not isinstance(raw, dict):
        raise Invalid("Нет описания машины")
    machine_id = _text(raw.get("machine_id"), 64).lower()
    if not re.fullmatch(r"[0-9a-f]{32}", machine_id):
        machine_id = ""
    product_uuid = _text(raw.get("product_uuid"), 64).lower()
    if not re.fullmatch(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}", product_uuid) \
            or product_uuid in JUNK_UUIDS:
        product_uuid = ""
    interfaces = []
    for item in (raw.get("interfaces") if isinstance(raw.get("interfaces"), list) else [])[:MAX_INTERFACES]:
        if not isinstance(item, dict):
            continue
        name = _text(item.get("name"), 32)
        if not name or name == "lo":
            continue
        mac = normalize_mac(item.get("mac"))
        addresses = [normalize_address(a) for a in (item.get("addresses") if isinstance(item.get("addresses"), list)
                                                    else [])[:16]]
        addresses = [a for a in addresses if a and not ipaddress.ip_address(a).is_loopback]
        for address in addresses or [""]:
            interfaces.append({"name": name, "mac": mac, "address": address})
    return Identity(
        machine_id=machine_id,
        product_uuid=product_uuid,
        hostname=_text(raw.get("hostname"), 128),
        version=_text(raw.get("version"), 32),
        script_hash=_text(raw.get("script_hash"), 64),
        route_mac=normalize_mac(raw.get("route_mac")),
        interfaces=tuple(interfaces[:MAX_INTERFACES]),
    )


def same_machine(row: dict[str, Any], ident: Identity) -> bool | None:
    """Та же ли машина: True, False или None (признаков не хватает)."""
    if row.get("product_uuid") and ident.product_uuid:
        return row["product_uuid"] == ident.product_uuid
    if row.get("machine_id") and ident.machine_id:
        return row["machine_id"] == ident.machine_id
    return None


_UPDATE_NOTES = ("Адрес ", "Запись хоста не обновлена")


def _without_update_note(note: str) -> str:
    """Комментарий агента без предупреждения правки хоста (оно пишется заново по отчёту)."""
    return "" if note.startswith(_UPDATE_NOTES) else note


def _description(ident: Identity) -> dict[str, Any]:
    return {name: getattr(ident, name) for name in tables.DESCRIPTION} | {"interfaces": list(ident.interfaces)}


def certificate_fingerprint(der: bytes) -> str:
    return hashlib.sha256(der).hexdigest()


def format_enroll_key(addresses: list[str], port: int, fingerprint: str, secret: str) -> str:
    payload = json.dumps({"a": addresses, "p": port, "f": fingerprint, "s": secret}, separators=(",", ":"))
    return ENROLL_KEY_PREFIX + base64.urlsafe_b64encode(payload.encode()).decode().rstrip("=")


def parse_enroll_key(text: str) -> dict[str, Any]:
    text = (text or "").strip()
    if not text.startswith(ENROLL_KEY_PREFIX):
        raise ValueError("Это не ключ регистрации агента")
    body = text[len(ENROLL_KEY_PREFIX):]
    data = json.loads(base64.urlsafe_b64decode(body + "=" * (-len(body) % 4)))
    if not isinstance(data, dict):
        raise ValueError("Повреждён ключ регистрации агента")
    return data


class AgentService:
    """Записи агентов и приём их отчётов (объект системного runtime)."""

    def __init__(self, settings_store: Any, hosts: Any, publish: Callable[[str, dict], Any], *,
                 exec_ssh: Callable[[Any, str, int], tuple[str, bool]] | None = None) -> None:
        self._settings = settings_store
        self._hosts = hosts
        self._publish = publish
        self._exec_ssh = exec_ssh
        self._lock = threading.RLock()
        self._priv_key = None
        self._fingerprint = ""
        self._live: dict[str, _Live] = {}
        self._tickets: dict[str, tuple[str, float]] = {}
        self._changed: set[str] = set()
        self._reported = threading.Condition(self._lock)
        self._reports: dict[str, float] = {}
        self._last_flush = time.monotonic()
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None
        # Сервер агентов (его состояние идёт в документ окна): задаёт runtime.
        self.server_status: Callable[[], dict[str, Any]] = lambda: {}
        # Задача редактора задач по iid (расписание заданий): задаёт runtime.
        self.find_task: Callable[[str], dict[str, Any] | None] = lambda _iid: None
        from core.agents.jobs import AgentJobs
        from core.agents.schedules import AgentSchedules

        self.jobs = AgentJobs(self)
        self.schedules = AgentSchedules(self)

    def agent_task(self, iid: str) -> dict[str, Any] | None:
        """Задачи редактора и встроенная задача, доступная только агентам."""
        from protocol.agents import AGENT_UPDATE_TASK

        if iid == AGENT_UPDATE_TASK:
            return {"iid": iid, "name": "Обновить агент"}
        return self.find_task(iid)

    # --- Параметры --------------------------------------------------------------------

    @property
    def _db(self):
        return self._settings.database

    def config(self) -> AgentsConfig:
        return load_agents_config(self._settings.document())

    def _save(self, config: AgentsConfig) -> None:
        document = self._settings.document()
        self._settings.replace_section("agents", section_document(config, document.get("agents")), "agents")

    def _update(self, change: Callable[[AgentsConfig], AgentsConfig]) -> AgentsConfig:
        with self._lock:
            config = self.config()
            if config.load_error:
                raise StorageError(f"{config.load_error}. Настройки агентов не сохраняются")
            updated = change(config)
            if updated != config:
                self._save(updated)
            return updated

    def settings(self) -> dict[str, Any]:
        return public_settings(self.config())

    def update_settings(self, changes: Any) -> tuple[AgentsConfig, AgentsConfig]:
        """(прежние, новые) параметры; неверное значение - Invalid."""
        before = self.config()
        merged = merge_settings(before, changes)
        after = self._update(lambda config: replace(merged, private_key=config.private_key,
                                                     enroll_secret=config.enroll_secret))
        return before, after

    # --- Ключи ------------------------------------------------------------------------

    def ensure_private_key(self):
        """Ключ TLS сервера агентов; при первом обращении создаётся и сохраняется."""
        from core.nodes.crypto import generate_keypair, private_key_from_base64, private_key_to_base64

        with self._lock:
            if self._priv_key is not None:
                return self._priv_key
            text = self.config().private_key
            if text.strip():
                try:
                    self._priv_key = private_key_from_base64(text)
                except ValueError:
                    raise ValueError("Повреждён ключ сервера агентов") from None
                return self._priv_key
            priv, _ = generate_keypair()
            encoded = private_key_to_base64(priv)
            self._update(lambda config: replace(config, private_key=encoded))
            log.info("Агенты: создан ключ сервера агентов")
            self._priv_key = priv
            return priv

    def fingerprint(self) -> str:
        """SHA-256 сертификата сервера (DER): его закрепляет агент."""
        from cryptography.hazmat.primitives import serialization

        from core.nodes.transport import node_certificate

        with self._lock:
            if not self._fingerprint:
                der = node_certificate(self.ensure_private_key()).public_bytes(serialization.Encoding.DER)
                self._fingerprint = certificate_fingerprint(der)
            return self._fingerprint

    def _enroll_secret(self) -> str:
        with self._lock:
            secret = self.config().enroll_secret
            if secret:
                return secret
            secret = secrets.random_token(24)
            self._update(lambda config: replace(config, enroll_secret=secret))
            return secret

    @staticmethod
    def local_addresses() -> list[str]:
        """Адреса IPv4 этой машины (без loopback и link-local) для ключа ручной установки."""
        try:
            import psutil
            import socket

            out = []
            for items in psutil.net_if_addrs().values():
                for item in items:
                    if item.family != socket.AF_INET:
                        continue
                    address = ipaddress.ip_address(item.address)
                    if not address.is_loopback and not address.is_link_local and str(address) not in out:
                        out.append(str(address))
            return out
        except Exception:  # noqa: BLE001 - без адресов ключ всё равно выдаётся
            return []

    def core_addresses(self, preferred: str = "") -> list[str]:
        config = self.config()
        if config.public_address:
            return [config.public_address]
        addresses = self.local_addresses()
        if preferred:
            addresses = [preferred] + [a for a in addresses if a != preferred]
        return addresses

    def enroll_key(self) -> dict[str, Any]:
        config = self.config()
        addresses = self.core_addresses()
        return {"enroll_key": format_enroll_key(addresses, config.listen_port, self.fingerprint(),
                                                self._enroll_secret()),
                "addresses": addresses, "port": config.listen_port, "fingerprint": self.fingerprint()}

    def regenerate_enroll_key(self) -> dict[str, Any]:
        secret = secrets.random_token(24)
        self._update(lambda config: replace(config, enroll_secret=secret))
        return self.enroll_key()

    def agent_config(self) -> dict[str, Any]:
        config = self.config()
        return {"interval_sec": config.interval_sec}

    # --- Тикеты мастера ---------------------------------------------------------------

    def issue_ticket(self, host_iid: str, reason: str = "тикет из окна «Агенты хостов»") -> str:
        """Одноразовый тикет регистрации агента на хосте; reason попадает в комментарий привязки."""
        self._hosts.get(host_iid)
        ticket = secrets.random_token(24)
        now = time.time()
        with self._lock:
            self._tickets = {key: value for key, value in self._tickets.items() if value[1] > now}
            self._tickets[secrets.hash_token(ticket)] = (host_iid, now + TICKET_TTL_SEC, reason)
        return ticket

    def _take_ticket(self, ticket: str) -> tuple[str, str] | None:
        with self._lock:
            found = self._tickets.pop(secrets.hash_token(ticket), None)
        if found is None or found[1] < time.time():
            return None
        return found[0], found[2]

    # --- Регистрация ------------------------------------------------------------------

    def enroll(self, body: Any, peer: str) -> dict[str, Any]:
        if not isinstance(body, dict):
            raise Invalid("Ожидается объект")
        ident = parse_identity(body.get("identity"))
        ticket = body.get("ticket")
        secret = body.get("enroll_secret")
        token = secrets.random_token(32)
        now = time.time()
        if isinstance(ticket, str) and ticket:
            taken = self._take_ticket(ticket)
            if taken is None:
                raise Unauthorized("Тикет регистрации агента недействителен или истёк")
            host_iid, reason = taken
            try:
                host = self._hosts.get(host_iid)
            except NotFound:
                raise Unauthorized("Хост тикета удалён") from None
            note = (f"Привязан автоматически {time.strftime('%d.%m.%Y %H:%M', time.localtime(now))}: "
                    f"{reason}, тикет хоста «{host.get('name') or host_iid}»; включены выполнение задач "
                    f"и обновление адреса и MAC")
            agent_id = self._enroll_bound(host_iid, ident, token, now, note)
            log.info("Агенты: агент %s (%s) привязан к хосту %s автоматически (%s), включены задачи "
                     "и обновление адреса и MAC", agent_id, ident.hostname or peer, host_iid, reason)
        elif isinstance(secret, str) and secret:
            expected = self.config().enroll_secret
            if not expected or not hmac.compare_digest(secret.encode(), expected.encode()):
                raise Unauthorized("Ключ регистрации агента не подходит")
            agent_id = self._enroll_manual(ident, token, now)
        else:
            raise Unauthorized("Нужен тикет или ключ регистрации")
        self._seen(agent_id, peer, 0, now)
        self._mark(agent_id)
        log.info("Агенты: зарегистрирован агент %s (%s)", agent_id, ident.hostname or peer)
        return {"agent_id": agent_id, "token": token, "config": self.agent_config()}

    def _enroll_bound(self, host_iid: str, ident: Identity, token: str, now: float, note: str) -> str:
        with self._lock, self._db.transaction() as conn:
            existing = tables.find(conn, "host_iid=?", (host_iid,))
            row = existing[0] if existing else None
            if row is None:
                row = next((item for item in tables.read_rows(conn) if same_machine(item, ident)), None)
            # Привязка тикетом мастера сразу включает обе отметки: агент выполняет задачи и
            # обновляет адрес и MAC своего хоста (оператор может снять их на вкладке «Агент»).
            values = {**_description(ident), "token_hash": secrets.hash_token(token), "host_iid": host_iid,
                      "state": "approved", "note": note, "update_host": True, "allow_jobs": True}
            if row is not None:
                if row["host_iid"] not in (None, host_iid):
                    # Машина была привязана к другому хосту: ссылка переходит на хост тикета.
                    log.info("Агенты: агент %s переходит к хосту %s", row["agent_id"], host_iid)
                tables.update_row(conn, row["agent_id"], values)
                return row["agent_id"]
            agent_id = uuid.uuid4().hex
            tables.insert_row(conn, {**values, "agent_id": agent_id, "origin": "wizard", "last_seen": now})
            return agent_id

    def _enroll_manual(self, ident: Identity, token: str, now: float) -> str:
        with self._lock, self._db.transaction() as conn:
            row = next((item for item in tables.read_rows(conn) if same_machine(item, ident)), None)
            if row is not None:
                tables.update_row(conn, row["agent_id"], {**_description(ident),
                                                          "token_hash": secrets.hash_token(token)})
                return row["agent_id"]
            agent_id = uuid.uuid4().hex
            tables.insert_row(conn, {**_description(ident), "agent_id": agent_id, "host_iid": None,
                                     "state": "pending", "token_hash": secrets.hash_token(token), "origin": "manual",
                                     "last_seen": now})
            return agent_id

    # --- Отчёт ------------------------------------------------------------------------

    def authenticate(self, header: str) -> dict[str, Any]:
        scheme, _, value = (header or "").partition(" ")
        agent_id, _, token = value.strip().partition(":")
        if scheme != "Agent" or not _ID.match(agent_id) or not token:
            raise Unauthorized("Нужен заголовок Authorization: Agent <id>:<токен>")
        row = tables.read_row(self._db, agent_id)
        if row is None or not secrets.verify_token(token, row["token_hash"]):
            raise Unauthorized("Агент не зарегистрирован в этом ядре")
        return row

    def report(self, header: str, body: Any, peer: str) -> dict[str, Any]:
        if not isinstance(body, dict):
            raise Invalid("Ожидается объект")
        row = self.authenticate(header)
        config = self.config()
        now = time.time()
        seq = body.get("seq")
        if type(seq) is not int or seq <= 0:
            raise Invalid("Нужен номер отчёта seq")
        peer = normalize_address(peer) or peer
        with self._lock:
            live = self._live.get(row["agent_id"])
            if live is not None and live.seq and seq <= live.seq:
                raise AgentRefused("Отчёт уже принят", 409)
            gap = max(5, (min(config.interval_sec, JOBS_POLL_SEC) if row["allow_jobs"] else config.interval_sec) // 2)
            if live is not None and live.seq and now - live.last_seen < gap:
                raise AgentRefused("Отчёты слишком часто", 429, int(gap - (now - live.last_seen)) + 1)
        ident = parse_identity(body.get("identity"))
        response: dict[str, Any] = {}
        if same_machine(row, ident) is False:
            row, reassigned = self._split_clone(row, ident, now)
            response["reassign"] = reassigned
            log.warning("Агенты: отчёт копии агента %s (%s), создана новая запись %s",
                        reassigned["previous"], ident.hostname, row["agent_id"])
        if row["state"] == "rejected":
            self._seen(row["agent_id"], peer, seq, now)
            raise AgentRefused("Агент отклонён оператором", 403)
        description = _description(ident)
        current = {name: row[name] for name in tables.DESCRIPTION} | {"interfaces": row["interfaces"]}
        if description != current:
            with self._lock, self._db.transaction() as conn:
                tables.update_row(conn, row["agent_id"], description)
            row.update(description)
            self._mark(row["agent_id"])
        self._seen(row["agent_id"], peer, seq, now)
        bound = row["state"] == "approved" and row["host_iid"]
        if bound and row["update_host"]:
            self._update_host(row, ident, peer)
        with self._lock:
            self._reports[row["host_iid"] or ""] = now
            self._reported.notify_all()
        answer = {**response, "state": "approved" if bound else "pending", **self.agent_config()}
        if bound and row["allow_jobs"]:
            answer["interval_sec"] = min(answer["interval_sec"], JOBS_POLL_SEC)
            jobs = self.jobs.dispatch(row, report_ms=seq)
            if jobs:
                answer["jobs"] = jobs
        return answer

    def _split_clone(self, row: dict[str, Any], ident: Identity, now: float) -> tuple[dict[str, Any], dict]:
        token = secrets.random_token(32)
        agent_id = uuid.uuid4().hex
        new_row = {**_description(ident), "agent_id": agent_id, "host_iid": None, "state": "pending",
                   "token_hash": secrets.hash_token(token), "origin": "clone",
                   "note": f"Копия агента «{row['hostname'] or row['agent_id']}»", "last_seen": now}
        with self._lock, self._db.transaction() as conn:
            tables.insert_row(conn, new_row)
        self._mark(agent_id)
        stored = tables.read_row(self._db, agent_id) or new_row
        return stored, {"agent_id": agent_id, "token": token, "previous": row["agent_id"]}

    def _update_host(self, row: dict[str, Any], ident: Identity, peer: str) -> None:
        """Адрес и MAC записи хоста по отчёту (отметка привязки update_host)."""
        try:
            host = self._hosts.get(row["host_iid"])
        except NotFound:
            return
        addresses = {item["address"] for item in ident.interfaces if item["address"]}
        macs = {item["mac"] for item in ident.interfaces if item["mac"]}
        changes: dict[str, Any] = {}
        note = ""
        current = str(host.get("host") or "")
        if is_ip(current) and normalize_address(current) not in addresses and peer in addresses \
                and peer != normalize_address(current):
            other = next((item for item in self._hosts.hosts()
                          if item["iid"] != host["iid"] and normalize_address(item.get("host")) == peer), None)
            if other is not None:
                note = f"Адрес {peer} уже указан у хоста «{other.get('name')}»: адрес хоста не изменён"
            else:
                changes["host"] = peer
        route_mac = next((item["mac"] for item in ident.interfaces if item["address"] == peer and item["mac"]),
                         ident.route_mac)
        if route_mac:
            known = normalize_mac(host.get("mac_address"))
            if not known or known not in macs:
                changes["mac_address"] = route_mac
        if changes:
            try:
                self._hosts.update_host(host["iid"], changes, None)
                log.info("Агенты: запись хоста %s обновлена по отчёту агента: %s", host["iid"], sorted(changes))
            except CoreError as error:
                note = f"Запись хоста не обновлена: {error.message}"
        # Предупреждение правки заменяет только прежнее предупреждение, комментарий привязки остаётся.
        note = note or _without_update_note(row["note"])
        if note != row["note"]:
            with self._lock, self._db.transaction() as conn:
                tables.update_row(conn, row["agent_id"], {"note": note})
            row["note"] = note
            self._mark(row["agent_id"])

    def _seen(self, agent_id: str, peer: str, seq: int, now: float) -> None:
        with self._lock:
            live = self._live.setdefault(agent_id, _Live())
            changed = not live.online or live.address != peer
            live.last_seen, live.address, live.online, live.dirty = now, peer, True, True
            if seq:
                live.seq = seq
        if changed:
            self._mark(agent_id)

    def _mark(self, agent_id: str) -> None:
        with self._lock:
            self._changed.add(agent_id)

    def hosts_changed(self) -> None:
        """Хосты удалены или дерево заменено: привязанные агенты могли остаться без хоста."""
        with self._lock:
            self._changed.update(agent_id for (agent_id,) in self._db.query(
                "SELECT agent_id FROM agents WHERE state='approved'"))

    def wait_report(self, host_iid: str, since: float, timeout: float) -> bool:
        """Дождаться отчёта агента хоста позже since (проверка установки мастером)."""
        deadline = time.monotonic() + timeout
        with self._lock:
            while self._reports.get(host_iid, 0) <= since:
                left = deadline - time.monotonic()
                if left <= 0 or self._stop.is_set():
                    return False
                self._reported.wait(min(left, 0.5))
            return True

    # --- Окно -------------------------------------------------------------------------

    def _view(self, row: dict[str, Any], hosts: dict[str, dict], bound_iids: set[str], interval: int,
              now: float) -> dict[str, Any]:
        with self._lock:
            live = self._live.get(row["agent_id"])
            last_seen = max(row["last_seen"], live.last_seen if live else 0)
            address = (live.address if live and live.address else row["address"])
        host = hosts.get(row["host_iid"] or "")
        state = row["state"]
        if state == "approved" and host is None:
            state = "pending"
        view = {
            "agent_id": row["agent_id"], "state": state, "origin": row["origin"],
            "host_iid": row["host_iid"] if host is not None else None,
            "host_name": host.get("name") if host else "", "host_address": host.get("host") if host else "",
            "hostname": row["hostname"], "version": row["version"], "update_host": row["update_host"],
            "allow_jobs": row["allow_jobs"],
            "outdated": bool(row["script_hash"]) and row["script_hash"] != self._script_hash(),
            "address": address, "route_mac": row["route_mac"], "interfaces": row["interfaces"],
            "last_seen": last_seen,
            "online": bool(last_seen) and now - last_seen <= interval * OFFLINE_FACTOR,
            "note": row["note"],
            "host_removed": row["state"] == "approved" and host is None,
        }
        if state != "approved":
            view["suggestions"] = self._suggestions(row, hosts, bound_iids, address)
        return view

    @staticmethod
    def _suggestions(row: dict[str, Any], hosts: dict[str, dict], bound: set[str], peer: str) -> list[dict]:
        macs = {item["mac"] for item in row["interfaces"] if item["mac"]}
        addresses = {item["address"] for item in row["interfaces"] if item["address"]} | ({peer} if peer else set())
        found: list[dict] = []
        for reason, test in (
            ("mac", lambda h: normalize_mac(h.get("mac_address")) in macs),
            ("address", lambda h: normalize_address(h.get("host")) in addresses),
            ("name", lambda h: bool(row["hostname"]) and str(h.get("name") or "").lower() in (
                row["hostname"].lower(), row["hostname"].split(".")[0].lower())),
        ):
            for iid, host in hosts.items():
                if iid in bound or any(item["iid"] == iid for item in found) or not test(host):
                    continue
                found.append({"iid": iid, "name": host.get("name"), "host": host.get("host"), "reason": reason})
        return found[:5]

    _hash_cache: str = ""

    def _script_hash(self) -> str:
        if not self._hash_cache:
            from core.agents.build_script import script_hash

            try:
                self._hash_cache = script_hash()
            except Exception:  # noqa: BLE001 - без скрипта устаревшие не отмечаются
                self._hash_cache = "-"
        return self._hash_cache

    def items(self) -> list[dict[str, Any]]:
        hosts = {host["iid"]: host for host in self._hosts.hosts()}
        rows = tables.read_rows(self._db)
        bound = {row["host_iid"] for row in rows if row["host_iid"] in hosts}
        interval = self.config().interval_sec
        now = time.time()
        return [self._view(row, hosts, bound, interval, now) for row in rows]

    def by_host(self) -> dict[str, dict[str, Any]]:
        """Агент каждого привязанного хоста (подсказка хоста в программе)."""
        return {item["host_iid"]: {"agent_id": item["agent_id"], "online": item["online"],
                                   "last_seen": item["last_seen"], "version": item["version"]}
                for item in self.items() if item["state"] == "approved" and item["host_iid"]}

    def document(self) -> dict[str, Any]:
        config = self.config()
        try:
            fingerprint = self.fingerprint()
        except ValueError as error:
            fingerprint = ""
            log.error("Агенты: %s", error)
        return {"settings": public_settings(config), "server": self.server_status(), "fingerprint": fingerprint,
                "load_error": config.load_error, "now": time.time(), "items": self.items()}

    def _row(self, agent_id: str) -> dict[str, Any]:
        row = tables.read_row(self._db, agent_id) if _ID.match(agent_id or "") else None
        if row is None:
            raise NotFound("Агент не найден")
        return row

    def approve(self, agent_id: str, body: Any) -> dict[str, Any]:
        """Одобрить агента: привязать к хосту (host_iid) или создать хост (create_host {name, folder})."""
        if not isinstance(body, dict):
            raise Invalid("Ожидается объект")
        row = self._row(agent_id)
        create = body.get("create_host")
        if create is not None:
            if not isinstance(create, dict):
                raise Invalid("create_host - объект")
            folder = create.get("folder") or []
            if not isinstance(folder, list) or not all(isinstance(part, str) for part in folder):
                raise Invalid("Папка - список имён")
            with self._lock:
                live = self._live.get(agent_id)
            address = (live.address if live else "") or row["address"] or next(
                (item["address"] for item in row["interfaces"] if item["address"]), "")
            if not address:
                raise Invalid("Адрес машины агента неизвестен: дождитесь отчёта агента")
            data = {"name": _text(create.get("name"), 128) or row["hostname"] or address, "host": address}
            mac = next((item["mac"] for item in row["interfaces"] if item["address"] == address and item["mac"]),
                       row["route_mac"])
            if mac:
                data["mac_address"] = mac
            _revision, host = self._hosts.create_host(folder, data, None)
            host_iid = host["iid"]
        else:
            host_iid = body.get("host_iid")
            if not isinstance(host_iid, str) or not host_iid:
                raise Invalid("Нужен host_iid или create_host")
            self._hosts.get(host_iid)
        replace_other = body.get("replace") is True
        with self._lock, self._db.transaction() as conn:
            others = [item for item in tables.find(conn, "host_iid=?", (host_iid,)) if item["agent_id"] != agent_id]
            if others and not replace_other:
                raise HostTaken("У хоста уже есть агент: замените его или выберите другой хост",
                                others[0]["agent_id"])
            for other in others:
                tables.update_row(conn, other["agent_id"], {"host_iid": None, "state": "pending",
                                                            "note": "Хост передан другому агенту",
                                                            "update_host": False, "allow_jobs": False})
                self._changed.add(other["agent_id"])
            tables.update_row(conn, agent_id, {"host_iid": host_iid, "state": "approved", "note": "",
                                               "update_host": row["update_host"] and row["host_iid"] == host_iid,
                                               "allow_jobs": row["allow_jobs"] and row["host_iid"] == host_iid})
        self._mark(agent_id)
        self.flush_events()
        return {"agent_id": agent_id, "host_iid": host_iid}

    def set_update_host(self, agent_id: str, enabled: Any) -> None:
        """Отметка привязки: агент обновляет адрес и MAC записи своего хоста."""
        if not isinstance(enabled, bool):
            raise Invalid("update_host - логическое значение")
        row = self._row(agent_id)
        if enabled and not (row["state"] == "approved" and row["host_iid"]):
            raise Invalid("Агент не привязан к хосту")
        with self._lock, self._db.transaction() as conn:
            tables.update_row(conn, agent_id, {"update_host": enabled, "note": row["note"] if enabled else _without_update_note(row["note"])})
        self._mark(agent_id)
        self.flush_events()

    def set_allow_jobs(self, agent_id: str, enabled: Any) -> None:
        """Отметка привязки: агент выполняет задачи оператора (выключена по умолчанию)."""
        if not isinstance(enabled, bool):
            raise Invalid("allow_jobs - логическое значение")
        row = self._row(agent_id)
        if enabled and not (row["state"] == "approved" and row["host_iid"]):
            raise Invalid("Агент не привязан к хосту")
        with self._lock, self._db.transaction() as conn:
            tables.update_row(conn, agent_id, {"allow_jobs": enabled})
        self._mark(agent_id)
        self.flush_events()

    def unbind(self, agent_id: str) -> None:
        """Отвязать агента от хоста: агент ждёт одобрения, его отчёты хост не меняют."""
        self._row(agent_id)
        with self._lock, self._db.transaction() as conn:
            tables.update_row(conn, agent_id, {"host_iid": None, "state": "pending", "note": "Отвязан от хоста",
                                               "update_host": False, "allow_jobs": False})
        self._mark(agent_id)
        self.flush_events()

    def reject(self, agent_id: str) -> None:
        self._row(agent_id)
        with self._lock, self._db.transaction() as conn:
            tables.update_row(conn, agent_id, {"state": "rejected", "host_iid": None, "update_host": False,
                                               "allow_jobs": False})
        self._mark(agent_id)
        self.flush_events()

    def forget(self, agent_id: str) -> None:
        """Забыть агента: токен перестаёт действовать (агент получит 401)."""
        self._row(agent_id)
        with self._lock, self._db.transaction() as conn:
            tables.delete_row(conn, agent_id)
            self._live.pop(agent_id, None)
        self._mark(agent_id)
        self.flush_events()

    def uninstall(self, agent_id: str) -> dict[str, Any]:
        """Удалить агент с хоста по SSH (учётные данные хоста) и забыть запись."""
        from core.agents.build_script import UNINSTALL_SCRIPT
        from core.commands.device import Device
        from core.services.vnc_host import shell_quote

        row = self._row(agent_id)
        if not row["host_iid"]:
            raise Invalid("Агент не привязан к хосту: удалите его с машины вручную (rpm -e dno-agent)")
        host = self._hosts.get(row["host_iid"])
        if self._exec_ssh is None:
            raise Invalid("SSH недоступен")
        output, ok = self._exec_ssh(Device.from_host(host), "sh -c " + shell_quote(UNINSTALL_SCRIPT), 60)
        if not ok:
            raise Invalid(f"Не удалось удалить агент с хоста: {output.strip()[-300:] or 'ошибка SSH'}")
        self.forget(agent_id)
        return {"ok": True}

    # --- Фоновый такт -----------------------------------------------------------------

    def start(self) -> None:
        if self._thread is not None:
            return
        self._stop.clear()
        self._thread = CtxThread(target=self._loop, name="agents-tick", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        with self._lock:
            self._reported.notify_all()
        thread, self._thread = self._thread, None
        if thread is not None:
            thread.join(timeout=3)
        self.flush_seen()

    def _loop(self) -> None:
        while not self._stop.wait(1.0):
            try:
                self._tick()
            except Exception:  # noqa: BLE001 - такт продолжается
                log.exception("Агенты: ошибка фонового такта")

    def _tick(self) -> None:
        interval = self.config().interval_sec
        now = time.time()
        try:
            self.jobs.tick()
        except Exception:  # noqa: BLE001
            log.exception("Агенты: ошибка такта заданий")
        try:
            self.schedules.tick()
        except Exception:  # noqa: BLE001
            log.exception("Агенты: ошибка такта расписания")
        with self._lock:
            for agent_id, live in self._live.items():
                if live.online and now - live.last_seen > interval * OFFLINE_FACTOR:
                    live.online = False
                    self._changed.add(agent_id)
        if time.monotonic() - self._last_flush >= FLUSH_SEC:
            self.flush_seen()
        self.flush_events()
        self.jobs.flush_events()

    def flush_events(self) -> None:
        with self._lock:
            changed, self._changed = sorted(self._changed), set()
        if changed:
            try:
                self._publish(CHANGED_EVENT, {"agent_ids": changed})
            except Exception:  # noqa: BLE001
                log.debug("Агенты: ошибка публикации события", exc_info=True)

    def flush_seen(self) -> None:
        """Время отчётов и адреса отправителей в базу одной транзакцией."""
        with self._lock:
            items = [(agent_id, live.last_seen, live.address) for agent_id, live in self._live.items() if live.dirty]
            for live in self._live.values():
                live.dirty = False
            self._last_flush = time.monotonic()
        if not items:
            return
        try:
            with self._db.transaction() as conn:
                tables.touch_rows(conn, items)
        except Exception:  # noqa: BLE001 - время отчёта не критично
            log.warning("Агенты: время отчётов не записано", exc_info=True)
