"""Runtime пользователей внутри службы.

Служба (системный runtime) по запросу брокера открывает для пользователя отдельный runtime на его
каталог данных (core/runtime.py, профиль tenant) и выдаёт ему токен. Один процесс, один сервер
uvicorn: диспетчер (core/service/dispatch.py) по токену отправляет запрос в приложение нужного
runtime. Runtime живёт, пока у пользователя есть открытая программа или работа (запись камер,
задание), затем выгружается.
"""

from __future__ import annotations

import logging
import threading
import time
from dataclasses import dataclass, field
from typing import Any, Callable

from core import context, session_user
from core.context import CtxThread
from core.errors import CoreError, DataLocked
from core.identity import ROLE_USER, Principal, identity_key, identity_name
from core.owner import OwnerWatch
from core.security import new_token, token_matches
from protocol import paths

log = logging.getLogger(__name__)

STARTING = "starting"
READY = "ready"
STOPPING = "stopping"
FAILED = "failed"
# Не чаще: повторная попытка после сбоя создания runtime.
RETRY_AFTER_FAILURE = 5.0


class TenantLimit(CoreError):
    """Открыто предельное число runtime пользователей."""

    code = "limit"
    status = 429


@dataclass
class Tenant:
    key: str
    identity: Any
    name: str
    state: str = STARTING
    runtime: Any = None
    app: Any = None
    token: str = ""
    # Тот же runtime для клиента администратора (root через pkexec, повышенный токен Windows): он работает с
    # данными пользователя и может менять параметры машины (запись уходит в системный runtime).
    admin_app: Any = None
    admin_token: str = ""
    error: str = ""
    error_code: str = ""
    failed_at: float = 0.0
    idle_since: float | None = None
    owners: OwnerWatch = field(default_factory=OwnerWatch)
    ready: threading.Event = field(default_factory=threading.Event)
    stopped: threading.Event = field(default_factory=threading.Event)

    def view(self, admin: bool = False) -> dict[str, Any]:
        """Ответ брокера: состояние runtime и, когда он готов, токен для клиента."""
        data: dict[str, Any] = {"state": self.state, "user": self.name}
        if self.state == READY:
            data.update({"token": self.admin_token if admin else self.token, "instance_id": self.runtime.instance_id,
                         "storage": "user", "base": str(self.runtime.base)})
        elif self.state == FAILED:
            data.update({"error": self.error, "code": self.error_code})
        return data


def default_factory(system: Any, identity: Any):
    """Runtime пользователя на его каталог данных (создание открывает базу правами пользователя)."""
    from core.runtime import CoreRuntime
    from protocol import paths

    if paths.portable_build():
        # Переносная сборка: данные одни (папка программы), их уже держит системный runtime службы.
        # Второй runtime на той же базе недопустим.
        raise CoreError("В переносной сборке у службы нет данных пользователей: запустите программу "
                        "от имени администратора")
    base = session_user.user_data_dir(identity)
    return CoreRuntime(base, storage_kind="user", profile="tenant", identity=identity, system=system)


class TenantManager:
    """Реестр runtime пользователей службы."""

    def __init__(self, system: Any, *, idle_seconds: float = 60.0, max_tenants: int = 16,
                 factory: Callable[[Any, Any], Any] | None = None) -> None:
        self.system = system
        self.idle_seconds = idle_seconds
        self.max_tenants = max_tenants
        self._factory = factory or default_factory
        self._lock = threading.RLock()
        self._tenants: dict[str, Tenant] = {}
        self._closing = threading.Event()
        self._reaper: CtxThread | None = None

    # --- Жизненный цикл менеджера --------------------------------------------------

    def start(self) -> None:
        if self._reaper is None:
            self._reaper = CtxThread(target=self._reap_loop, name="tenant-reaper", daemon=True)
            self._reaper.start()

    def stop_all(self, timeout: float = 30.0) -> None:
        """Остановка службы: все runtime пользователей закрываются параллельно."""
        self._closing.set()
        with self._lock:
            tenants = list(self._tenants.values())
        deadline = time.monotonic() + timeout
        for tenant in tenants:
            tenant.ready.wait(max(0.0, deadline - time.monotonic()))
            self._unload(tenant)
        for tenant in tenants:
            tenant.stopped.wait(max(0.0, deadline - time.monotonic()))

    # --- Запросы брокера -------------------------------------------------------------

    def ensure(self, identity: Any, pid: int | None = None) -> Tenant:
        """Runtime пользователя: существующий (с учётом нового клиента-владельца) или новый, STARTING."""
        key = identity_key(identity)
        while True:
            with self._lock:
                if self._closing.is_set():
                    raise TenantLimit("Служба останавливается")
                tenant = self._tenants.get(key)
                if tenant is not None and tenant.state == STOPPING:
                    wait_for = tenant
                else:
                    wait_for = None
                    if tenant is not None and tenant.state in (STARTING, READY):
                        if pid:
                            tenant.owners.add(pid)
                        tenant.idle_since = None
                        return tenant
                    if tenant is not None and tenant.state == FAILED and \
                            time.monotonic() - tenant.failed_at < RETRY_AFTER_FAILURE:
                        return tenant
                    live = [item for item in self._tenants.values() if item.state in (STARTING, READY)]
                    if len(live) >= self.max_tenants:
                        raise TenantLimit(f"Открыто предельное число пользователей ({self.max_tenants})")
                    tenant = Tenant(key, identity, identity_name(identity))
                    if pid:
                        tenant.owners.add(pid)
                    self._tenants[key] = tenant
                    CtxThread(target=self._create, args=(tenant,), name=f"tenant-start-{key}", daemon=True).start()
                    return tenant
            wait_for.stopped.wait(30)
            with self._lock:
                if self._tenants.get(key) is wait_for:
                    self._tenants.pop(key, None)

    def get(self, identity: Any) -> Tenant | None:
        with self._lock:
            return self._tenants.get(identity_key(identity))

    def resolve(self, token: str | None) -> Tenant | None:
        """Runtime по токену запроса (только готовые)."""
        access = self.resolve_access(token)
        return access[0] if access else None

    def resolve_access(self, token: str | None) -> tuple[Tenant, bool] | None:
        """Runtime и признак «токен администратора» по токену запроса (только готовые)."""
        if not token:
            return None
        with self._lock:
            tenants = [tenant for tenant in self._tenants.values() if tenant.state == READY]
        for tenant in tenants:
            if token_matches(tenant.token, token):
                return tenant, False
            if tenant.admin_token and token_matches(tenant.admin_token, token):
                return tenant, True
        return None

    def touch(self, tenant: Tenant) -> None:
        tenant.idle_since = None

    def tenants(self) -> list[Tenant]:
        with self._lock:
            return list(self._tenants.values())

    # --- Создание и выгрузка ---------------------------------------------------------

    def _create(self, tenant: Tenant) -> None:
        try:
            runtime = self._factory(self.system, tenant.identity)
            runtime.unload_callback = lambda _runtime, tenant=tenant: self._unload(tenant)
            try:
                runtime.start_tenant()
            except BaseException:
                runtime.db.close()
                raise
            from core.api.app import create_app

            principal = Principal(role=ROLE_USER, name=tenant.name, identity=tenant.identity, machine_rights=False)
            tenant.app = create_app(runtime, principal)
            tenant.admin_app = create_app(runtime, Principal(role=ROLE_USER, name=tenant.name, identity=tenant.identity,
                                                             machine_rights=True))
            tenant.runtime = runtime
            tenant.token = runtime.token
            tenant.admin_token = new_token()
            tenant.state = READY
            log.info("Runtime пользователя %s открыт (%s)", tenant.name or tenant.key, runtime.base)
        except DataLocked as exc:
            self._fail(tenant, exc.message, "data_locked")
        except Exception as exc:  # noqa: BLE001 - причина уходит клиенту
            log.exception("Runtime пользователя %s не открылся", tenant.name or tenant.key)
            self._fail(tenant, str(exc) or type(exc).__name__, "failed")
        finally:
            tenant.ready.set()

    def _fail(self, tenant: Tenant, message: str, code: str) -> None:
        tenant.error, tenant.error_code = message, code
        tenant.failed_at = time.monotonic()
        tenant.state = FAILED

    def _unload(self, tenant: Tenant) -> None:
        with self._lock:
            if tenant.state != READY:
                return
            tenant.state = STOPPING
        CtxThread(target=self._stop, args=(tenant,), name=f"tenant-stop-{tenant.key}", daemon=True).start()

    def _stop(self, tenant: Tenant) -> None:
        try:
            tenant.runtime.stop_tenant()
            log.info("Runtime пользователя %s выгружен", tenant.name or tenant.key)
        except Exception:  # noqa: BLE001 - выгрузка не должна оставлять запись навсегда
            log.exception("Ошибка выгрузки runtime пользователя %s", tenant.name or tenant.key)
        finally:
            with self._lock:
                if self._tenants.get(tenant.key) is tenant:
                    self._tenants.pop(tenant.key, None)
            # Токен пользователя Windows (копия, полученная брокером) закрывается вместе с runtime.
            close = getattr(tenant.identity, "close", None)
            if callable(close):
                close()
            tenant.stopped.set()

    @staticmethod
    def busy(tenant: Tenant) -> bool:
        """Есть ли у runtime клиенты или работа, которую нельзя прерывать."""
        runtime = tenant.runtime
        if runtime is None:
            return True
        return bool(runtime.hub.client_count() or tenant.owners.alive() or runtime.cameras.has_active()
                    or runtime.local_recording.has_active() or runtime.jobs.current() is not None)

    def _reap_loop(self) -> None:
        while not self._closing.wait(1.0):
            now = time.monotonic()
            for tenant in self.tenants():
                if tenant.state != READY:
                    continue
                try:
                    if self.busy(tenant):
                        tenant.idle_since = None
                    elif tenant.idle_since is None:
                        tenant.idle_since = now
                    elif now - tenant.idle_since >= self.idle_seconds:
                        log.info("Runtime пользователя %s не нужен: выгрузка", tenant.name or tenant.key)
                        self._unload(tenant)
                except Exception:  # noqa: BLE001 - наблюдатель не должен падать
                    log.exception("Ошибка проверки runtime пользователя")


def current_label() -> str:
    return context.label()
