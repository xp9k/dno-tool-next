"""Вход в веб-интерфейс: проверка пароля один раз и сессия в cookie.

Пароль проверяется только при входе (локальные пользователи, затем LDAP); дальше
браузер предъявляет случайный токен сессии в cookie `dno_session` (HttpOnly,
SameSite=Strict): скрипт страницы его не видит, чужой сайт не отправит.
Изменяющие запросы дополнительно требуют заголовок `X-Dno-Request: 1` (защита от
подделки запроса). Сессия отзывается выходом, сменой пароля или удалением
пользователя и изменением настроек LDAP; живёт 12 часов без запросов, не дольше
7 суток.
"""

from __future__ import annotations

import hashlib
import hmac
import ipaddress
import secrets
import threading
import time
from dataclasses import dataclass, field
from typing import Any, Callable

from core.secrets import verify_password
from core.web.config import WebConfig

COOKIE_NAME = "dno_session"
CSRF_HEADER = "X-Dno-Request"
IDLE_TTL = 12 * 3600
ABSOLUTE_TTL = 7 * 24 * 3600
MAX_SESSIONS = 4096
# Одноразовая ссылка входа, которую окно программы открывает в браузере.
TICKET_TTL = 60
MAX_TICKETS = 64


def _local_fingerprint(username: str, password: str) -> str:
    return hashlib.sha256(f"local\0{username}\0{password}".encode()).hexdigest()


def _ldap_fingerprint(cfg: WebConfig) -> str:
    from core.web.ldap_auth import _signature

    return "ldap:" + _signature(cfg.ldap)


def authenticate(cfg: WebConfig, username: str, password: str) -> tuple[str, str] | None:
    """(владелец, отпечаток учётной записи) или None.

    Локальный пользователь перекрывает каталог: его логин в LDAP не отправляется.
    Пустой пароль отклоняется до запроса (в LDAP это анонимный вход).
    """
    username = username.strip()
    if not username or not password:
        return None
    for user in cfg.users:
        if user.username == username:
            if user.password and verify_password(password, user.password):
                return username, _local_fingerprint(username, user.password)
            return None
    if not cfg.ldap.enabled:
        return None
    from core.web.ldap_auth import canonical_username, get_ldap_verifier

    try:
        verified = get_ldap_verifier().verify(cfg.ldap, username, password)
    except Exception:  # noqa: BLE001 - недоступный каталог - отказ во входе
        return None
    if not verified:
        return None
    return canonical_username(username), _ldap_fingerprint(cfg)


def local_operator(cfg: WebConfig) -> tuple[str, str] | None:
    """(владелец, отпечаток) первого локального пользователя с паролем или None.

    От его имени программа открывает страницы веб-сервера по одноразовой ссылке.
    """
    for user in cfg.users:
        if user.username and user.password:
            return user.username, _local_fingerprint(user.username, user.password)
    return None


def session_valid_for(cfg: WebConfig, owner: str, fingerprint: str) -> bool:
    """Учётная запись сессии всё ещё та же (пароль и настройки каталога не менялись)."""
    if fingerprint.startswith("ldap:"):
        return bool(cfg.ldap.enabled) and fingerprint == _ldap_fingerprint(cfg) and not any(
            user.username.lower() == owner for user in cfg.users)
    return any(user.username == owner and user.password and fingerprint == _local_fingerprint(owner, user.password)
               for user in cfg.users)


@dataclass
class Session:
    token_hash: str
    owner: str
    fingerprint: str
    created: float = field(default_factory=time.monotonic)
    last_seen: float = field(default_factory=time.monotonic)
    # Выбранные в интерфейсе хосты (iid): восстанавливаются после обновления страницы.
    selected_hosts: list = field(default_factory=list)


class SessionStore:
    """Сессии веб-интерфейса в памяти ядра (хранятся хэши токенов)."""

    def __init__(self, config: Callable[[], WebConfig]) -> None:
        self._config = config
        self._lock = threading.Lock()
        self._sessions: dict[str, Session] = {}
        # Хэш билета -> (владелец, отпечаток, путь страницы, время выдачи).
        self._tickets: dict[str, tuple[str, str, str, float]] = {}

    @staticmethod
    def _hash(token: str) -> str:
        return hashlib.sha256(token.encode()).hexdigest()

    def create(self, owner: str, fingerprint: str) -> str:
        token = secrets.token_urlsafe(32)
        with self._lock:
            self._expire_locked(time.monotonic())
            if len(self._sessions) >= MAX_SESSIONS:
                oldest = min(self._sessions.values(), key=lambda session: session.last_seen)
                self._sessions.pop(oldest.token_hash, None)
            digest = self._hash(token)
            self._sessions[digest] = Session(digest, owner, fingerprint)
        return token

    def _expire_locked(self, now: float) -> None:
        for digest, session in list(self._sessions.items()):
            if now - session.last_seen > IDLE_TTL or now - session.created > ABSOLUTE_TTL:
                del self._sessions[digest]

    def resolve(self, token: str | None) -> Session | None:
        if not token:
            return None
        now = time.monotonic()
        digest = self._hash(token)
        with self._lock:
            session = self._sessions.get(digest)
            if session is None:
                return None
            if now - session.last_seen > IDLE_TTL or now - session.created > ABSOLUTE_TTL:
                del self._sessions[digest]
                return None
            session.last_seen = now
        # Проверка учётной записи вне блокировки: чтение настроек.
        if not session_valid_for(self._config(), session.owner, session.fingerprint):
            self.drop(token)
            return None
        return session

    def drop(self, token: str | None) -> None:
        if token:
            with self._lock:
                self._sessions.pop(self._hash(token), None)

    def revoke_invalid(self) -> int:
        """Отозвать сессии, чья учётная запись изменилась (вызов после сохранения настроек)."""
        cfg = self._config()
        with self._lock:
            stale = [digest for digest, session in self._sessions.items()
                     if not session_valid_for(cfg, session.owner, session.fingerprint)]
            for digest in stale:
                del self._sessions[digest]
        return len(stale)

    def issue_ticket(self, owner: str, fingerprint: str, target: str) -> str:
        """Одноразовый билет входа на TICKET_TTL секунд; target - путь страницы этого сервера."""
        if not target.startswith("/") or target.startswith("//"):
            raise ValueError("Путь страницы должен начинаться с одной косой черты")
        token = secrets.token_urlsafe(32)
        now = time.monotonic()
        with self._lock:
            for digest, ticket in list(self._tickets.items()):
                if now - ticket[3] > TICKET_TTL:
                    del self._tickets[digest]
            while len(self._tickets) >= MAX_TICKETS:
                oldest = min(self._tickets, key=lambda digest: self._tickets[digest][3])
                del self._tickets[oldest]
            self._tickets[self._hash(token)] = (owner, fingerprint, target, now)
        return token

    def redeem_ticket(self, token: str | None) -> tuple[str, str] | None:
        """(токен новой сессии, путь страницы) или None: билет неизвестен, устарел или учётная запись сменилась."""
        if not token:
            return None
        with self._lock:
            ticket = self._tickets.pop(self._hash(token), None)
        if ticket is None or time.monotonic() - ticket[3] > TICKET_TTL:
            return None
        owner, fingerprint, target, _issued = ticket
        if not session_valid_for(self._config(), owner, fingerprint):
            return None
        return self.create(owner, fingerprint), target

    def clear(self) -> None:
        with self._lock:
            self._sessions.clear()
            self._tickets.clear()

    def count(self) -> int:
        with self._lock:
            return len(self._sessions)


def origin_allowed(headers: Any, public_url: str = "") -> bool:
    """WebSocket и изменяющие запросы - только со своего адреса: Origin совпадает с Host
    или с внешним адресом `public_url` (обратный прокси может подменять Host)."""
    origin = headers.get("origin")
    if not origin:
        return True
    from urllib.parse import urlsplit

    netloc = urlsplit(origin).netloc.lower()
    if netloc == headers.get("host", "").lower():
        return True
    if public_url:
        public = urlsplit(public_url)
        return urlsplit(origin).scheme.lower() == public.scheme.lower() and netloc == public.netloc.lower()
    return False


INSECURE_TRANSPORT_MESSAGE = (
    "Терминал и файлы работают только по HTTPS. Включите HTTPS в настройках "
    "веб-сервера или откройте интерфейс на самом компьютере"
)


def is_secure_transport(scheme: str, client_host: str | None, public_url: str = "") -> bool:
    """Разрешено ли передавать оболочку и файлы по этому соединению.

    HTTPS самого сервера виден как схема; запрос с этого же компьютера не выходит в
    сеть; внешний `public_url` означает, что TLS завершает обратный прокси.
    """
    if scheme in ("https", "wss"):
        return True
    if client_host:
        try:
            if ipaddress.ip_address(client_host).is_loopback:
                return True
        except ValueError:
            if client_host == "localhost":
                return True
    return bool(public_url)
