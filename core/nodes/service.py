"""Служба нод: ключи этой ноды, записи удалённых нод, рукопожатие и служебные команды.

Ключи и параметры ноды хранятся в разделе `nodes` настроек, записи нод - в таблице
`nodes` (`core.nodes.config`, `core.nodes.tables`).
Закрытая часть служебного мастер-ключа живёт только в памяти до выхода. Реестр
сессий сервера ноды (challenge, токены подключившихся) - здесь же: перегенерация
ключа доступа отзывает сессии, выданные по старому ключу.

Доступ односторонний: для подключения к ноде достаточно её ключа доступа (открытый
ключ TLS + секрет); своего ключа другой стороне передавать не нужно.

Рукопожатие клиента: hello (сертификат уже сверен транспортом, версия протокола
совпадает) -> challenge -> verify с HMAC секрета, при отказе - подписью мастер-ключом.

События: `nodes.changed` {type, iid?} - изменились записи или настройки нод.
"""

from __future__ import annotations

import logging
import secrets
import socket
import ssl
import threading
import time
import uuid
from dataclasses import replace
from typing import Any, Callable

from core.nodes import tables
from core.nodes.config import NodeRecord, NodesConfig, load_nodes_config, record_rows, section_document
from core.nodes.crypto import (
    fingerprint_from_pubkey,
    format_access_key,
    generate_access_secret,
    generate_keypair,
    parse_access_key,
    private_key_from_base64,
    private_key_to_base64,
    public_key_to_base64,
)

log = logging.getLogger(__name__)

CHANGED_EVENT = "nodes.changed"
# Версия протокола нод: другая версия на ноде - понятный отказ, а не сбой разбора.
PROTOCOL_VERSION = 2
CHALLENGE_TTL_SEC = 60
TOKEN_TTL_SEC = 12 * 3600
# Неавторизованный клиент может запрашивать challenge: число ожидающих ограничено.
MAX_PENDING_CHALLENGES = 1024


class NodeSession:
    __slots__ = ("token", "owner", "kind", "client_name", "expires")

    def __init__(self, token: str, owner: str, kind: str, client_name: str = "") -> None:
        self.token = token
        # owner - "<kind>-<client_id>": владелец заданий, миниатюр и ссылок VNC.
        self.owner = owner
        self.kind = kind  # "key" (ключ доступа) или "master"
        self.client_name = client_name
        self.touch()

    def touch(self) -> None:
        self.expires = time.time() + TOKEN_TTL_SEC

    @property
    def expired(self) -> bool:
        return time.time() > self.expires


class SessionRegistry:
    """Challenge и сессии подключившихся нод. Одна сессия на владельца."""

    def __init__(self) -> None:
        self._lock = threading.RLock()
        self._challenges: dict[str, float] = {}
        self._sessions: dict[str, NodeSession] = {}
        self._by_owner: dict[str, str] = {}

    def create_challenge(self) -> str | None:
        challenge = secrets.token_hex(32)
        with self._lock:
            now = time.time()
            for value, expires in list(self._challenges.items()):
                if expires < now:
                    del self._challenges[value]
            if len(self._challenges) >= MAX_PENDING_CHALLENGES:
                return None
            self._challenges[challenge] = now + CHALLENGE_TTL_SEC
        return challenge

    def take_challenge(self, challenge: str) -> bool:
        with self._lock:
            expires = self._challenges.pop(challenge, None)
        return expires is not None and time.time() <= expires

    def create_session(self, owner: str, kind: str, client_name: str = "") -> str:
        with self._lock:
            old = self._by_owner.get(owner)
            if old is not None:
                self._sessions.pop(old, None)
            token = secrets.token_urlsafe(32)
            self._sessions[token] = NodeSession(token, owner, kind, client_name)
            self._by_owner[owner] = token
        return token

    def get_session(self, token: str) -> NodeSession | None:
        with self._lock:
            session = self._sessions.get(token)
        if session is None or session.expired:
            return None
        session.touch()
        return session

    def owners(self, kind: str | None = None) -> list[str]:
        with self._lock:
            return [s.owner for s in self._sessions.values() if kind is None or s.kind == kind]

    def clear(self, kind: str | None = None) -> list[str]:
        """Отозвать сессии (все или одного вида) и незавершённые рукопожатия; вернуть владельцев."""
        removed = []
        with self._lock:
            for token, session in list(self._sessions.items()):
                if kind is None or session.kind == kind:
                    self._sessions.pop(token, None)
                    self._by_owner.pop(session.owner, None)
                    removed.append(session.owner)
            self._challenges.clear()
        return removed


class NodeService:
    def __init__(self, settings_store: Any, publish: Callable[[str, dict], Any]) -> None:
        self._settings = settings_store
        self._publish_event = publish
        self._lock = threading.RLock()
        self._priv_key = None
        # Закрытая часть служебного мастер-ключа: только в памяти процесса.
        self._master_key = None
        self._diagnostics: dict[str, dict[str, Any]] = {}
        self.sessions = SessionRegistry()
        from core.nodes.transport import NodeTrust

        self.trust = NodeTrust()
        # Отзыв доступа подключившихся (миниатюры, ссылки экрана): регистрирует сервер ноды.
        self._revoke_listeners: list[Callable[[list[str], str | None], None]] = []

    # --- Настройки ------------------------------------------------------------------

    def _rows(self) -> list[dict[str, Any]]:
        from core.errors import StorageError

        try:
            return tables.read_rows(self._settings.database)
        except StorageError:
            return []

    def config(self) -> NodesConfig:
        return load_nodes_config(self._settings.document(), self._rows())

    def _save(self, config: NodesConfig) -> None:
        document = self._settings.document()
        rows = record_rows(config, self._rows())
        self._settings.replace_section("nodes", section_document(config, document.get("nodes")), "nodes",
                                       also=lambda conn: tables.write_rows(conn, rows))

    def _update(self, change: Callable[[NodesConfig], NodesConfig]) -> NodesConfig:
        with self._lock:
            config = self.config()
            if config.load_error:
                from core.errors import StorageError

                raise StorageError(f"{config.load_error}. Настройки нод не сохраняются")
            updated = change(config)
            if updated != config:
                self._save(updated)
            return updated

    def _publish(self, data: dict[str, Any]) -> None:
        try:
            self._publish_event(CHANGED_EVENT, data)
        except Exception:  # noqa: BLE001 - подписчик не отменяет изменение
            log.debug("Ноды: ошибка публикации события", exc_info=True)

    # --- Ключи ----------------------------------------------------------------------

    def ensure_private_key(self):
        """Служебный ключ сервера; при первом обращении создаётся и сохраняется."""
        with self._lock:
            if self._priv_key is not None:
                return self._priv_key
            text = self.config().private_key
            if text.strip():
                try:
                    self._priv_key = private_key_from_base64(text)
                except ValueError:
                    raise ValueError("Повреждён ключ ноды: восстановите или явно замените его") from None
                return self._priv_key
            priv, _ = generate_keypair()
            encoded = private_key_to_base64(priv)
            self._update(lambda config: replace(config, private_key=encoded))
            log.info("Ноды: создана новая пара ключей ноды (сохранена в настройках)")
            self._priv_key = priv
            return priv

    def get_public_key_str(self) -> str:
        return public_key_to_base64(self.ensure_private_key().public_key())

    def get_fingerprint(self) -> str:
        return fingerprint_from_pubkey(self.get_public_key_str())

    def get_access_secret(self) -> str:
        with self._lock:
            secret = self.config().access_secret
            if secret:
                return secret
            secret = generate_access_secret()
            self._update(lambda config: replace(config, access_secret=secret))
            log.info("Ноды: создан ключ доступа ноды")
            return secret

    def get_access_key(self) -> str:
        """Ключ доступа для передачи операторам других нод."""
        return format_access_key(self.get_public_key_str(), self.get_access_secret())

    def regenerate_access_key(self) -> None:
        """Новый ключ доступа; подключения по старому отзываются, по мастер-ключу - нет."""
        secret = generate_access_secret()
        self._update(lambda config: replace(config, access_secret=secret))
        self.revoke_peer_access("key")
        self._publish({"type": "access_key_regenerated"})

    def get_instance_id(self) -> str:
        """Идентификатор этой копии для сессий на удалённых нодах."""
        with self._lock:
            value = self.config().instance_id
            if value:
                return value
            value = uuid.uuid4().hex
            try:
                self._update(lambda config: replace(config, instance_id=value))
            except Exception:  # noqa: BLE001 - идентификатор нужен и без записи
                log.warning("Ноды: идентификатор копии не сохранён")
            return value

    def add_revoke_listener(self, listener: Callable[[list[str], str | None], None]) -> None:
        self._revoke_listeners.append(listener)

    def revoke_peer_access(self, kind: str | None = None) -> None:
        """Отозвать доступ подключившихся нод, не останавливая запущенные задания.

        `kind`: None - все сессии, "key" - подключения по ключу доступа.
        """
        owners = self.sessions.clear(kind)
        for listener in list(self._revoke_listeners):
            try:
                listener(owners, kind)
            except Exception:  # noqa: BLE001
                log.warning("Ноды: ошибка отзыва доступа", exc_info=True)

    # --- Служебный мастер-ключ ------------------------------------------------------

    @staticmethod
    def master_key_supported() -> bool:
        from core.nodes.master import master_key_enabled

        return master_key_enabled()

    def has_master_key(self) -> bool:
        return self._master_key is not None and self.master_key_supported()

    def _master_private(self):
        return self._master_key if self.master_key_supported() else None

    def import_master_key(self, text: str) -> tuple[bool, str]:
        """Загрузить служебный ключ в память до выхода; на диск он не пишется."""
        from core.nodes.master import load_master_key

        try:
            key = load_master_key(text)
        except ValueError as error:
            return False, str(error)
        with self._lock:
            self._master_key = key
        self._publish({"type": "master_key"})
        return True, "Служебный ключ загружен до закрытия программы"

    def remove_master_key(self) -> None:
        with self._lock:
            if self._master_key is None:
                return
            self._master_key = None
        self._publish({"type": "master_key"})

    def lift_ban(self, text: str = "") -> tuple[bool, str]:
        """Снять блокировку копии: ключом из `text` или загруженным служебным."""
        from core.nodes.ban import lift_ban, remove_ban
        from core.nodes.master import DISABLED_MESSAGE

        if text:
            ok, message = lift_ban(text)
        elif self._master_private() is None:
            return False, DISABLED_MESSAGE if not self.master_key_supported() else "Загрузите служебный ключ"
        else:
            ok, message = remove_ban()
        if ok:
            self._publish({"type": "ban"})
        return ok, message

    # --- Записи нод -------------------------------------------------------------------

    def nodes(self) -> list[NodeRecord]:
        return list(self.config().nodes)

    def node(self, iid: str) -> NodeRecord | None:
        return next((record for record in self.config().nodes if record.iid == iid), None) if iid else None

    def node_by_pubkey(self, pubkey: str) -> NodeRecord | None:
        return next((record for record in self.config().nodes if record.pubkey == pubkey), None)

    def add_node(self, name: str, host: str, port: int, access_key: str = "", *,
                 pubkey: str = "") -> tuple[bool, str, NodeRecord | None]:
        """Добавить ноду по её ключу доступа.

        Без ключа доступа нужен загруженный мастер-ключ и открытый ключ TLS,
        полученный `probe_master_node`: такая нода подключается, пока ключ загружен.
        """
        from core.nodes.transport import node_base_url

        name, host = (name or "").strip(), (host or "").strip()
        if not name or not host:
            return False, "Заполните имя и хост", None
        if type(port) is not int or not 1 <= port <= 65535:
            return False, "Порт должен быть целым числом от 1 до 65535", None
        try:
            node_base_url(host, port)
        except ValueError:
            return False, "Укажите имя хоста или IP без схемы, пути и порта", None
        secret = ""
        if (access_key or "").strip():
            try:
                pubkey, secret = parse_access_key(access_key)
            except ValueError as error:
                return False, str(error), None
        elif not (pubkey and self.has_master_key()):
            return False, "Укажите ключ доступа ноды", None
        if not fingerprint_from_pubkey(pubkey):
            return False, "Ключ ноды невалиден", None
        record = NodeRecord(iid=uuid.uuid4().hex, name=name, host=host, port=port, pubkey=pubkey, secret=secret,
                            autoconnect=True)
        with self._lock:
            if self.node_by_pubkey(pubkey):
                return False, "Эта нода уже добавлена", None
            self._update(lambda config: replace(config, nodes=(*config.nodes, record)))
        self._publish({"type": "added", "iid": record.iid})
        return True, "Нода добавлена", record

    def update_node(self, iid: str, name: str | None = None, host: str | None = None, port: int | None = None,
                    access_key: str | None = None, autoconnect: bool | None = None) -> tuple[bool, str]:
        """Изменить запись; None - поле не меняется. Новый ключ доступа - после его смены на ноде."""
        from core.nodes.transport import node_base_url

        with self._lock:
            record = self.node(iid)
            if record is None:
                return False, "Нода не найдена"
            changes: dict[str, Any] = {}
            if name is not None:
                changes["name"] = name.strip()
            if port is not None:
                if type(port) is not int or not 1 <= port <= 65535:
                    return False, "Порт должен быть целым числом от 1 до 65535"
                changes["port"] = port
            if host is not None:
                try:
                    node_base_url(host, port or record.port)
                except ValueError:
                    return False, "Укажите имя хоста или IP без схемы, пути и порта"
                changes["host"] = host.strip()
            if access_key is not None:
                try:
                    pubkey, secret = parse_access_key(access_key)
                except ValueError as error:
                    return False, str(error)
                duplicate = self.node_by_pubkey(pubkey)
                if duplicate is not None and duplicate.iid != iid:
                    return False, "Эта нода уже добавлена"
                changes["pubkey"] = pubkey
                changes["secret"] = secret
            if autoconnect is not None:
                changes["autoconnect"] = bool(autoconnect)
            updated = replace(record, **changes)
            if not updated.host:
                return False, "Укажите хост"
            if updated == record:
                return True, "Настройки не изменились"
            self._update(lambda config: replace(
                config, nodes=tuple(updated if item.iid == iid else item for item in config.nodes)))
        self._publish({"type": "updated", "iid": iid})
        return True, "Нода обновлена"

    def delete_node(self, iid: str) -> tuple[bool, str]:
        with self._lock:
            if self.node(iid) is None:
                return False, "Нода не найдена"
            self._update(lambda config: replace(config, nodes=tuple(r for r in config.nodes if r.iid != iid)))
            self._diagnostics.pop(iid, None)
        self._publish({"type": "deleted", "iid": iid})
        return True, "Нода удалена"

    def set_listen_settings(self, port: int, enabled: bool) -> bool:
        if type(port) is not int or not 1 <= port <= 65535:
            return False
        self._update(lambda config: replace(config, listen_port=port, listen_enabled=bool(enabled)))
        self._publish({"type": "listen_settings", "port": port, "enabled": bool(enabled)})
        return True

    def set_show_in_tree(self, show: bool) -> None:
        self._update(lambda config: replace(config, show_in_tree=bool(show)))
        self._publish({"type": "show_in_tree", "show": bool(show)})

    # --- Рукопожатие (клиентская сторона) ---------------------------------------------

    def connect(self, host: str, port: int, pubkey: str, timeout: float = 10.0) -> Any:
        """HTTP-клиент ноды с закреплённым сертификатом (сверка ключа - при первом подключении)."""
        from core.nodes.transport import http_client, node_base_url

        context = self.trust.context(host, port, pubkey, timeout=min(timeout, 5.0))
        return http_client(context, node_base_url(host, port), timeout)

    def _authenticate(self, client: Any, pubkey: str, secret: str, *, master_only: bool = False) -> tuple[str, str]:
        """Токен ключом доступа, при отказе - мастер-ключом; (токен, ошибка), одно из них пустое."""
        from core.nodes.crypto import access_proof
        from core.nodes.master import sign_master_challenge

        master = self._master_private()
        attempts = []
        if secret and not master_only:
            attempts.append(("proof", lambda challenge: access_proof(secret, pubkey, challenge)))
        if master is not None:
            attempts.append(("master_signature",
                             lambda challenge: sign_master_challenge(master, pubkey, challenge)))
        if not attempts:
            if master_only:
                return "", "Нужен служебный ключ: загрузите его"
            error = ("Открытый ключ ноды сохранён, но отсутствует секрет доступа. "
                     "Укажите полный ключ доступа из настроек удалённой ноды")
            if self.master_key_supported():
                error += " либо загрузите служебный ключ"
            return "", error
        error = ""
        for field_name, respond in attempts:
            response = client.post("/api/node/challenge", json={})
            if response.status_code != 200:
                return "", f"challenge: HTTP {response.status_code}"
            challenge_hex = (response.json() or {}).get("challenge", "")
            if not challenge_hex:
                return "", "challenge: пустой ответ"
            response = client.post("/api/node/verify", json={
                "challenge": challenge_hex, "client_id": self.get_instance_id(),
                "client_name": socket.gethostname()[:128],
                field_name: respond(bytes.fromhex(challenge_hex)),
            })
            if response.status_code == 403:
                error = "Ключ доступа не подходит: возьмите действующий в настройках удалённой ноды"
                continue
            if response.status_code != 200:
                return "", f"verify: HTTP {response.status_code}"
            token = (response.json() or {}).get("token", "")
            return (token, "") if token else ("", "verify: нет токена")
        return "", error

    @staticmethod
    def check_hello(hello: dict[str, Any], pubkey: str) -> str:
        """Текст отказа или пусто: ответ hello от той ноды и той версии протокола."""
        if hello.get("pubkey") != pubkey:
            return "Ключ ноды не совпадает с доверенным (возможна подмена)"
        if hello.get("protocol") != PROTOCOL_VERSION:
            return "Нода работает с другой версией протокола: обновите программу на ноде"
        return ""

    def _failure(self, iid: str, error: BaseException) -> str:
        """Текст и стадия диагностики сбоя подключения (текст ответа ноды не показывается)."""
        import httpx

        if isinstance(error, ValueError):
            self.record_diagnostic(iid, stage="tls", error="Ключ TLS не совпал с ключом доступа")
            return "Ключ TLS ноды не совпадает с ключом доступа (возможна подмена)"
        if isinstance(error, httpx.TimeoutException | TimeoutError | socket.timeout):
            self.record_diagnostic(iid, stage="connect", error="Таймаут")
            return "Нода не отвечает (таймаут)"
        if isinstance(error, ssl.SSLError | httpx.ConnectError) and "CERTIFICATE" in str(error).upper():
            self.record_diagnostic(iid, stage="tls", error="Сертификат ноды не подтверждён")
            return "TLS не подтверждён: сертификат ноды сменился или это не нода dno-tool"
        if isinstance(error, ssl.SSLError):
            self.record_diagnostic(iid, stage="tls", error="Ошибка TLS")
            return "Ошибка TLS: на этом адресе не нода dno-tool или другая версия программы"
        if isinstance(error, OSError | httpx.TransportError):
            self.record_diagnostic(iid, stage="connect", error="Нет соединения")
            return "Нода недоступна (нет соединения)"
        self.record_diagnostic(iid, stage="handshake", error=type(error).__name__)
        return f"Некорректный ответ ноды: {type(error).__name__}"

    def handshake(self, iid: str, timeout: float = 10.0) -> tuple[bool, str, dict[str, Any] | None]:
        """hello -> challenge -> verify; (успех, сообщение, {token, name, version, fingerprint, capabilities,
        thumbnail_backends})."""
        from core.nodes.ban import BAN_MESSAGE, is_banned

        record = self.node(iid)
        if record is None:
            return False, "Нода не найдена", None
        if not record.pubkey:
            return False, "Не сохранён открытый ключ ноды. Укажите полный ключ доступа", None
        if is_banned():
            self.record_diagnostic(iid, stage="blocked", error="Копия программы заблокирована")
            return False, BAN_MESSAGE, None
        self.record_diagnostic(iid, stage="handshake")
        client = None
        try:
            client = self.connect(record.host, record.port, record.pubkey, timeout)
            response = client.get("/api/node/hello")
            if response.status_code != 200:
                self.record_diagnostic(iid, stage="hello", error=f"HTTP {response.status_code}")
                return False, f"HTTP {response.status_code}", None
            hello = response.json()
            refusal = self.check_hello(hello, record.pubkey)
            if refusal:
                self.record_diagnostic(iid, stage="hello", error=refusal)
                return False, refusal, None
            token, error = self._authenticate(client, record.pubkey, record.secret)
            if not token:
                self.record_diagnostic(iid, stage="verify", error=error)
                return False, error, None
            capabilities = hello.get("capabilities") or {}
            self.record_diagnostic(iid, stage="ready", error="", version=hello.get("version", ""))
            backends = hello.get("thumbnail_backends", [])
            return True, "Соединено", {
                "token": token, "name": hello.get("name", ""), "version": hello.get("version", ""),
                "fingerprint": hello.get("fingerprint", ""), "capabilities": capabilities,
                "thumbnail_backends": [b for b in backends if b in ("veyon", "vnc")] if isinstance(backends, list)
                else [],
            }
        except Exception as error:  # noqa: BLE001 - причина - в тексте и диагностике
            if not isinstance(error, ValueError):
                # Сертификат мог смениться (новая версия программы на ноде): сверить заново в следующий раз.
                self.trust.forget(record.host, record.port, record.pubkey)
            return False, self._failure(iid, error), None
        finally:
            if client is not None:
                client.close()

    def probe_master_node(self, host: str, port: int) -> tuple[bool, str, str]:
        """Подключиться мастер-ключом без ключа доступа; (успех, сообщение, открытый ключ TLS).

        Ключ TLS принимается при первом подключении и возвращается для закрепления в записи.
        """
        from core.nodes.ban import BAN_MESSAGE, is_banned
        from core.nodes.transport import check_certificate, fetch_certificate

        if is_banned():
            return False, BAN_MESSAGE, ""
        if self._master_private() is None:
            return False, "Укажите ключ доступа ноды", ""
        try:
            der = fetch_certificate(host, port)
            from cryptography import x509

            pubkey = public_key_to_base64(x509.load_der_x509_certificate(der).public_key())
            check_certificate(der, pubkey)
        except ValueError:
            return False, "Укажите имя хоста или IP без схемы, пути и порта", ""
        except OSError:
            return False, "Нода недоступна (нет соединения)", ""
        except Exception:  # noqa: BLE001
            return False, "Сервер не похож на ноду dno-tool", ""
        client = None
        try:
            client = self.connect(host, port, pubkey)
            hello = client.get("/api/node/hello").json()
            refusal = self.check_hello(hello, pubkey)
            if refusal:
                return False, refusal, ""
            token, error = self._authenticate(client, pubkey, "")
            return (True, "Соединено", pubkey) if token else (False, error, "")
        except Exception as error:  # noqa: BLE001
            return False, f"Нода недоступна: {type(error).__name__}", ""
        finally:
            if client is not None:
                client.close()

    # --- Служебные команды удалённой ноде ----------------------------------------------

    def _service_request(self, iid: str, path: str, payload: dict[str, Any], *,
                         master_only: bool = False) -> tuple[bool, str, dict[str, Any]]:
        """Собственная сессия к ноде и одна служебная команда; токен не кэшируется."""
        record = self.node(iid)
        if record is None:
            return False, "Нода не найдена", {}
        if not record.pubkey:
            return False, "Не сохранён открытый ключ ноды. Укажите полный ключ доступа", {}
        client = None
        try:
            client = self.connect(record.host, record.port, record.pubkey)
            refusal = self.check_hello(client.get("/api/node/hello").json(), record.pubkey)
            if refusal:
                return False, refusal, {}
            token, error = self._authenticate(client, record.pubkey, record.secret, master_only=master_only)
            if not token:
                return False, error, {}
            response = client.post(path, json=payload, headers={"Authorization": f"Node {token}"})
            if response.status_code != 200:
                detail = ""
                if response.headers.get("content-type", "").startswith("application/json"):
                    detail = str((response.json() or {}).get("detail") or "")
                return False, detail or f"Нода отклонила команду (HTTP {response.status_code})", {}
            body = response.json() or {}
            if not body.get("ok"):
                return False, "Нода отклонила команду", {}
            return True, "", body
        except Exception as error:  # noqa: BLE001
            return False, self._failure(iid, error), {}
        finally:
            if client is not None:
                client.close()

    def wipe_remote_node(self, iid: str) -> tuple[bool, str]:
        ok, message, _ = self._service_request(iid, "/api/node/killswitch", {"confirm": "WIPE"})
        return (True, "Нода очищена и завершает работу") if ok else (False, message)

    def block_remote_node(self, iid: str) -> tuple[bool, str]:
        ok, message, _ = self._service_request(iid, "/api/node/block", {})
        return (True, "Нода заблокирована") if ok else (False, message)

    def unblock_remote_node(self, iid: str) -> tuple[bool, str]:
        from core.nodes.master import DISABLED_MESSAGE

        if not self.master_key_supported():
            return False, DISABLED_MESSAGE
        if not self.has_master_key():
            return False, "Снять блокировку можно только служебным ключом"
        ok, message, body = self._service_request(iid, "/api/node/unblock", {}, master_only=True)
        return (True, str(body.get("message") or "Блокировка снята")) if ok else (False, message)

    # --- Диагностика -------------------------------------------------------------------

    def record_diagnostic(self, iid: str, **values: Any) -> None:
        with self._lock:
            state = self._diagnostics.setdefault(iid, {})
            state.update(values)
            if values.get("stage") == "ready":
                state["last_success"] = time.time()

    def get_diagnostics(self, iid: str) -> dict[str, Any]:
        with self._lock:
            return dict(self._diagnostics.get(iid, {}))
