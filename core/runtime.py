"""Жизненный цикл процесса ядра.

Порядок запуска: блокировка экземпляра -> настройки и данные -> сервисы -> токен ->
сокет -> uvicorn. Файл обнаружения пишется из lifespan, когда приложение готово
принимать запросы (сокет уже слушает, соединения ждут в очереди).

Порядок завершения: событие `core.shutdown` и закрытие потоков событий -> остановка
uvicorn -> остановка сервисов -> удаление файла обнаружения и токена -> снятие
блокировки.
"""

from __future__ import annotations

import json
import logging
import os
import socket
import threading
import time
import uuid
from pathlib import Path

import uvicorn

from core.api.app import create_app
from core.commands import env as command_env
from core.commands.jobs import JobService
from core.commands.store import CommandStore
from core.events import EventHub
from core.lock import InstanceLock
from core.net.reachability import ReachabilityProber, effective_max_inflight
from core.security import new_token, write_private_file
from core.services.status import StatusService
from core import context, logging_setup, secrets, session_user
from core.context import CtxThread
from core.errors import Busy, Invalid, NotFound
from core.hosts import screen
from core.settings import CoreSettings, settings_from_document
from core.storage.db import Database
from core.storage.hosts import HostStore
from core.storage.secret_fields import TLS_SECTION
from core.storage.settings import SettingsStore
from core.scanner.service import ScanService
from core.hosts.control import HostControlService
from core.setup.service import SetupService
from core.setup.install import SetupInstallService
from core.hosts.info import HostInfoService
from core.hosts.device_info.service import DeviceInfoService
from core.hosts.polkit import PolkitService
from core.hosts.kde.sessions import KdeSessionService
from core.hosts.recording.local import LocalStreamRecorder
from core.hosts.recording.service import RecordingService
from core.net.pinger import PingerService
from core.hosts.diagnostics.service import DiagnosticsService
from core.hosts.clone.service import CloneService
from core.hosts.partitions.service import PartitionService
from core.hosts.snapshots.service import SnapshotService
from core.cameras.recording import CameraRecordingService
from core.cameras.store import CameraStore
from core.media.diagnostics import MediaDiagnosticsService
from core.net.topology_service import TopologyService
from core.services.monitor import ResourceMonitor
from core.services.pools import register_pool
from core.web.config import load_web_config
from core.web.server import WebServerManager
from core.nodes.absent import NoNodeClients
from core.nodes.client import NodeClientManager
from core.nodes.server import NodeServerManager
from core.nodes.service import NodeService
from core.sftp.service import SftpService
from core.services.features import FeatureService, host_control_features, veyon_features
from core.services.vnc_host import VncHostService
from core.thumbnails.scheduler import ThumbnailScheduler
from core.thumbnails.service import ThumbnailService
from core.thumbnails.vnc import VncBackend
from core.veyon.backend import VeyonBackend
from core.veyon.admin import VeyonAdmin
from core.veyon.service import VeyonService
from protocol import API_VERSION, __version__
from protocol.models import Discovery, EventType
from protocol import paths
from protocol.hosts import split_host_ref

log = logging.getLogger(__name__)

# Не запускать сервер ноды при старте ядра (тесты: порт 8801 и брандмауэр машины не трогаются).
NO_NODE_SERVER_ENV = "DNO_NO_NODE_SERVER"
NO_AGENT_SERVER_ENV = "DNO_NO_AGENT_SERVER"
# Тесты не занимают порт приёма DNO Recovery (8810).
NO_RECOVERY_LISTENER_ENV = "DNO_NO_RECOVERY_LISTENER"

EXIT_OK = 0
EXIT_ALREADY_RUNNING = 3
EXIT_FAILED = 1


class CoreRuntime:
    def __init__(
        self,
        base: Path,
        *,
        host: str = "127.0.0.1",
        port: int | None = None,
        exit_when_idle: float | None = None,
        storage_kind: str = "user",
        service: bool = False,
        owner_pid: int | None = None,
        profile: str = "system",
        identity: session_user.SessionUser | None = None,
        system: "CoreRuntime | None" = None,
    ) -> None:
        self.base = base
        # Профиль: "system" - обычное ядро (portable, администратор, системный runtime службы);
        # "tenant" - runtime пользователя внутри службы: данные пользователя, чужие (машинные)
        # настройки, веб и ноды - у системного runtime (`machine`), своего сокета и файлов обнаружения нет.
        self.profile = profile
        self.tenant = profile == "tenant"
        if self.tenant and system is None:
            raise ValueError("Runtime пользователя создаётся рядом с системным")
        self.identity = identity
        self.system = system
        self.machine: CoreRuntime = system if self.tenant and system is not None else self
        if not self.tenant:
            paths.set_active_dir(base)
        # Место хранения: "user" (~/.dno-tool) или "system" (<папка программы>/data).
        self.storage_kind = storage_kind
        # Служба: системные данные, остановку присылает SCM/systemd, а не клиент.
        self.service_mode = service or self.tenant
        # Как запущено ядро: "service" - служба, "owned" - программой на время её работы
        # (owner_pid), "standalone" - вручную (разработка, тесты; --exit-when-idle).
        self.mode = "service" if self.service_mode else ("owned" if owner_pid else "standalone")
        self.owner_pid = owner_pid
        from core.owner import OwnerWatch

        self.owners = OwnerWatch()
        self.host = host
        self.port_override = port
        self.exit_when_idle = exit_when_idle
        self.version = __version__
        self.instance_id = uuid.uuid4().hex
        self.started_at = time.time()
        self.token = ""
        self.settings = CoreSettings()
        self.hub = EventHub()
        # Ключ секретов - до хранилищ: учётные данные и секреты нод раскрываются им.
        if self.tenant:
            # Ключ пользователя читается его правами и не становится общим ящиком процесса.
            with session_user.as_identity(identity):
                box = secrets.load_box(paths.secret_key_file(base), dpapi_scope="user")
        else:
            try:
                secrets.configure(paths.secret_key_file(base),
                                  dpapi_scope="machine" if storage_kind == "system" else "user")
            except (OSError, secrets.SecretError) as exc:
                log.error("Ключ защиты секретов недоступен: %s", exc)
            box = secrets.store_box()
        # Ящик секретов привязан к базе: хранилища защищают и раскрывают секреты им, а не общим
        # ящиком процесса.
        self.db = Database(paths.database_file(base), version=__version__, identity=identity, box=box)
        # Состояние runtime (настройки SSH, ключи, пул сканера, ящик секретов) принадлежит ему, а не
        # процессу. Режимы с одним runtime делают его контекстом по умолчанию: код без привязки
        # (тесты отдельных модулей, потоки вне запуска) видит то же, что и раньше.
        label = f"user:{getattr(identity, 'name', '') or storage_kind}" if self.tenant else storage_kind
        self.ctx = context.RuntimeContext(label, identity=identity, box=self.db.box)
        if not self.tenant:
            context.set_default(self.ctx)
        self.store = HostStore(self.db, on_change=self._hosts_changed)
        self.settings_store = SettingsStore(self.db, on_change=self._settings_changed,
                                            machine=system.settings_store if self.tenant and system else None)
        # Ключ TLS ядра (экраны хостов, DNO Recovery): один на машину, у runtime пользователя - ключ службы.
        from core.tls_key import STATE as TLS_KEY_STATE, TlsKey

        if self.tenant:
            self.tls_key = self.machine.tls_key
        else:
            self.tls_key = TlsKey(self.settings_store)
            self.tls_key.guard = self._check_tls_key_change
        self.ctx.state(TLS_KEY_STATE, lambda: self.tls_key)
        if not self.tenant:
            self._apply_log_settings()
        # Учётные данные (логин и секрет) хостов и камер: свои таблицы, ссылки хостов - внешний ключ.
        from core.storage.credentials import CredentialStore

        self.credentials = CredentialStore(self.db, on_change=self._credentials_changed, hosts=self.store)
        # Пользовательские панели: кнопки ссылаются на задачи, удаление задачи убирает её кнопки.
        from core.storage.toolbar import ToolbarStore

        self.toolbar = ToolbarStore(self.db, on_change=self._toolbar_changed)
        self.commands = CommandStore(self.db, on_change=self._commands_changed,
                                     on_toolbar_change=self._toolbar_changed)
        # Данные инструментов: runtime.storage.tool("имя") (core/storage/tooldata.py).
        from core.storage.tooldata import StorageHub

        self.storage = StorageHub(self.db, self.hub.publish)
        # Ноды: ключи и записи, сервер ноды на nodes.listen_port (HTTPS, вне loopback), подключения
        # оператора к удалённым нодам. Хост ноды в API - «<iid хоста>@<iid ноды>».
        if self.tenant:
            # Ноды и веб у службы: пользователь видит их состояние (просмотр), ведёт их системный runtime.
            self.nodes = self.machine.nodes
            self.node_clients = NoNodeClients()
        else:
            self.nodes = NodeService(self.settings_store, self._nodes_changed)
            self.node_clients = NodeClientManager(self.nodes, self.hub.publish, self.hub.publish_volatile)
            self.node_clients.on_host_online = self._node_host_online
            # Снимки карточек хостов нод - в общий кэш (окно сравнивает с ними).
            self.node_clients.on_device_snapshot = lambda ref, data: self.device_info.remember_external(ref, data)
        self.jobs = JobService(self.hub, self.store, self.node_clients)
        self.vnc_host = VncHostService()
        self.veyon = VeyonService(exec_ssh=self.vnc_host.exec_ssh)
        self.veyon_admin = VeyonAdmin(self.veyon)
        self.scanner = ScanService(self.hub, self.settings_store.scanner_settings)
        self.sftp = SftpService(self.hub, self.store.get)
        self.setup = SetupService(self)
        self.setup_install = SetupInstallService(self)
        self.polkit = PolkitService(self.hub.publish, self.store.get)
        self.kde = KdeSessionService(self.hub.publish, self.store.get)
        # Запись трансляций хостов на этот компьютер: как запись камер, принадлежит ядру.
        self.local_recording = LocalStreamRecorder(self.hub.publish)
        self.recording = RecordingService(self.hub.publish, self.store.get, self.local_recording)
        self.pinger = PingerService(self.hub.publish)
        self.camera_store = CameraStore(self.settings_store, self.credentials)
        # Записью камер владеет ядро: она идёт независимо от окон клиента.
        self.cameras = CameraRecordingService(self.camera_store, self.hub.publish, lambda: self._prober)
        self.media_diagnostics = MediaDiagnosticsService(self.hub.publish)
        self.topology = TopologyService(self.hub.publish)
        # Веб-сервер управления: свой порт и вход, приложение создаётся при запуске.
        if self.tenant:
            self.web = self.machine.web
            self.node_server = self.machine.node_server
        else:
            self.web = WebServerManager(lambda: load_web_config(self.settings_store), self._create_web_app,
                                        self.hub.publish)
            self.node_server = NodeServerManager(self, self.nodes, self.hub.publish)
            # Предложенный свободный порт одного сервера не должен совпасть с портом другого.
            self.web.avoid_ports = lambda: {self.nodes.config().listen_port, self.agents.config().listen_port}
            self.node_server.avoid_ports = lambda: {load_web_config(self.settings_store).port,
                                                    self.agents.config().listen_port}
        # Агенты хостов: сервер отчётов на agents.listen_port (HTTPS, вне loopback), записи агентов и правка
        # записей хостов по отчётам; как веб и ноды - у системного runtime.
        if self.tenant:
            self.agents = self.machine.agents
            self.agent_server = self.machine.agent_server
        else:
            from core.agents.server import AgentServerManager
            from core.agents.service import AgentService

            self.agents = AgentService(self.settings_store, self.store, self.hub.publish,
                                       exec_ssh=self.vnc_host.exec_ssh)
            self.agent_server = AgentServerManager(self, self.agents, self.hub.publish)
            self.agents.server_status = self.agent_server.status
            self.agents.find_task = self.commands.find
            self.agent_server.avoid_ports = lambda: {load_web_config(self.settings_store).port,
                                                     self.nodes.config().listen_port}
        self.monitor = ResourceMonitor(lambda: self.thumbnails, lambda: self.thumbnail_scheduler, self.veyon,
                                       self.veyon_admin, self.settings_store, self.store.hosts,
                                       owner=self.ctx.id if self.tenant else None)
        self.diagnostics = DiagnosticsService(self.hub.publish, self.store.get, self.settings_store.document,
                                              self._diagnostics_veyon_key)
        self.snapshots = SnapshotService(self.hub.publish, self.store.get, self.settings_store.document,
                                         self._execution_threads)
        self.clone = CloneService(self.hub.publish, self._clone_host, self.settings_store.document,
                                  self._execution_threads, self.has_stream)
        self.partitions = PartitionService(self.hub.publish, self.store.get, self.settings_store.document,
                                           self.has_stream, self.clone.host_busy)
        self.clone.agent_busy = lambda iid: self.partitions.agents.get(iid) is not None
        self.clone.partition_lock = self.partitions.reservation_lock
        self.clone.recovery_session = self.partitions.available_recovery
        self.clone.recovery_refusal = self.partitions.recovery_refusal
        self.clone.recovery_jobs = self.partitions
        self.partitions.inspected = self.clone.remember
        from core.hosts.clone.store import ImageStore

        self.image_store = ImageStore(self.settings_store.document, self.base)
        self.partitions.clone = self.clone
        self.partitions.image_store = self.image_store
        from core.hosts.partitions.jobs import RecoveryJobs

        self.partitions.jobs = RecoveryJobs(self.storage, self.hub.publish)
        self.partitions.host_list = self.store.hosts
        self.partitions.update_host = self.store.update_host
        # Приём подключений DNO Recovery: один порт на машину, у системного runtime.
        if self.tenant:
            self.recovery_listener = self.machine.recovery_listener
        else:
            from core.hosts.partitions.recovery_server import RecoveryListener

            self.recovery_listener = RecoveryListener(self.settings_store.document, self._accept_recovery,
                                                      self.hub.publish)
            self.recovery_listener.avoid_ports = lambda: {load_web_config(self.settings_store).port,
                                                          self.nodes.config().listen_port,
                                                          self.agents.config().listen_port}
        self.partitions.recovery_listener = self.recovery_listener
        self.device_info = DeviceInfoService(self.hub.publish, self.store.get, self.settings_store.raw_document,
                                             lambda: self.credentials.signature("hosts"))
        from core.services.updater import UpdateService

        self.updates = UpdateService(self.hub.publish)
        self.host_control = HostControlService(close_connections=self.veyon.close_connection)
        self.features = FeatureService(self.hub, self.store.hosts, self._execution_threads,
                                       {**veyon_features(self.veyon), **host_control_features(self.host_control)})
        self.features.node_clients = self.node_clients
        self.status: StatusService | None = None
        self.thumbnails: ThumbnailService | None = None
        self.thumbnail_scheduler: ThumbnailScheduler | None = None
        self.host_info: HostInfoService | None = None
        # Программы, которым нужны сведения о хостах при пинге (параметр программы, не ядра): client_id.
        # Значение - живые поля подсказки хоста, которые выбрала программа (для хостов нод и веба).
        self._info_clients: dict[str, list[str]] = {}
        self._prober: ReachabilityProber | None = None
        self._lock = InstanceLock(paths.lock_file(base), identity=identity)
        # Подписчики на смену настроек службы (пользовательские runtime): их машинные параметры - отсюда.
        self._machine_listeners: list = []
        # Пользовательский runtime просит службу выгрузить его (вместо остановки процесса).
        self.unload_callback = None
        # Runtime пользователей службы (только у системного runtime в режиме службы).
        self.tenants = None
        self.broker_server = None
        self._server: uvicorn.Server | None = None
        self._port = 0
        self._shutdown_requested = threading.Event()
        # Подписки статусов: client_id -> отмеченные в дереве iid.
        self._subscriptions: dict[str, set[str]] = {}
        # Открытые потоки событий по client_id: подписки живут, пока есть поток.
        self._client_streams: dict[str, int] = {}
        self._clients_lock = threading.Lock()

    # --- Запуск -----------------------------------------------------------------

    def run(self) -> int:
        if self.owner_pid and not self.owners.add(self.owner_pid):
            log.error("Программа, запустившая ядро (PID %s), уже завершилась", self.owner_pid)
            return EXIT_FAILED
        if self.service_mode:
            # Ядро администратора отдаёт данные службе и завершается: ждём его блокировку.
            deadline = time.monotonic() + 30
            while not self._lock.acquire() and time.monotonic() < deadline:
                time.sleep(0.5)
        if not self._lock.held and not self._lock.acquire():
            log.error("Ядро для %s уже запущено (блокировка %s)", self.base, self._lock.path)
            return EXIT_ALREADY_RUNNING
        try:
            with context.bind(self.ctx):
                return self._run_locked()
        finally:
            self._lock.release()
            self.db.close()

    def _start_services(self) -> None:
        """Сервисы runtime: хранилища, проверка доступности, миниатюры, веб и ноды (у системного)."""
        self.settings = settings_from_document(self.settings_store.document())
        self._configure_keys()
        if self.service_mode:
            # Служба: локальные команды задач выполняет клиент задания.
            from core.commands.local_delegate import LocalRunHub, set_delegate

            set_delegate(LocalRunHub(self.hub.publish, lambda: self.jobs.client_id))
        self.store.load()
        self.partitions.attach_recovery_data(self.storage.tool("recovery").hosts)
        self.partitions.restore_jobs()
        self.commands.load()
        command_env.configure(self.settings_store, self.credentials)
        self._prober = ReachabilityProber(effective_max_inflight(self.settings.thread_count))
        # Проверка доступности - не пул Python, но видна в мониторе ресурсов.
        register_pool(self._prober)
        self.status = StatusService(self._prober, self.hub, self.settings)
        self._sync_status()
        self.status.start()
        document = self.settings_store.document()
        self.veyon.configure(document)
        self.thumbnails = ThumbnailService({"vnc": VncBackend(), "veyon": VeyonBackend(self.veyon)})
        self.thumbnails.configure(document)
        self.thumbnail_scheduler = ThumbnailScheduler(self.thumbnails, self.hub, self.store.hosts, self.status.online)
        self.status.add_listener(self.thumbnail_scheduler.online_changed)
        self.thumbnail_scheduler.start()
        self.host_info = HostInfoService(self.hub.publish, self.store.get, self.status.online,
                                         lambda: self.settings.thread_count,
                                         fields=self._info_fields)
        self.status.add_result_listener(self._host_ping_result)
        if self.tenant:
            return
        if load_web_config(self.settings_store).enabled:
            # Запуск ждёт секунды и не должен задерживать ядро.
            CtxThread(target=self.web.start, name="web-autostart", daemon=True).start()
        # Заблокированная копия не открывает SSH (команды, терминал, файлы, питание, сведения).
        from core.nodes.ban import install_ssh_guard

        install_ssh_guard()
        if self.nodes.config().listen_enabled and os.environ.get(NO_NODE_SERVER_ENV, "") != "1":
            CtxThread(target=self.node_server.start, name="node-autostart", daemon=True).start()
        self.agents.start()
        if self.agents.config().listen_enabled and os.environ.get(NO_AGENT_SERVER_ENV, "") != "1":
            CtxThread(target=self.agent_server.start, name="agents-autostart", daemon=True).start()
        self.node_clients.sync()
        if os.environ.get(NO_RECOVERY_LISTENER_ENV, "") != "1":
            CtxThread(target=self.recovery_listener.start, name="recovery-listen-start", daemon=True).start()

    def _run_locked(self) -> int:
        self._start_services()

        self.token = new_token()
        write_private_file(paths.token_file(self.base), self.token)

        port = self.settings.core_port if self.port_override is None else self.port_override
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            if os.name != "nt":
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind((self.host, port))
            sock.listen(128)
        except OSError as exc:
            sock.close()
            log.error("Не удалось занять порт %s:%s: %s", self.host, port, exc)
            self._stop_services()
            return EXIT_FAILED
        self._port = sock.getsockname()[1]

        app = create_app(self)
        if self.service_mode and self.settings.broker_enabled:
            from core.service.dispatch import TenantDispatcher
            from core.service.tenants import TenantManager

            self.tenants = TenantManager(self, idle_seconds=self.settings.tenant_idle_seconds,
                                         max_tenants=self.settings.max_tenants)
            self.tenants.start()
            app = TenantDispatcher(app, self.tenants)
            self._start_broker()
            # Поток без контекста runtime не должен молча получить состояние чужого runtime.
            context.enable_strict()
        config = uvicorn.Config(
            app,
            log_config=None,
            access_log=False,
            lifespan="on",
            timeout_graceful_shutdown=3,
            ws="websockets-sansio",
        )
        self._server = uvicorn.Server(config)
        if self.exit_when_idle:
            CtxThread(target=self._idle_watch, name="core-idle", daemon=True).start()
        if self.mode == "owned":
            CtxThread(target=self._owner_watch, name="core-owner", daemon=True).start()
        CtxThread(target=self._config_watch, name="core-config", daemon=True).start()
        try:
            self._server.run(sockets=[sock])
        finally:
            self._stop_services()
            self._remove_runtime_files()
            sock.close()
        log.info("Ядро остановлено")
        return EXIT_OK

    # --- Runtime пользователя внутри службы -----------------------------------------

    def add_machine_listener(self, listener) -> None:
        self._machine_listeners.append(listener)

    def remove_machine_listener(self, listener) -> None:
        if listener in self._machine_listeners:
            self._machine_listeners.remove(listener)

    def start_tenant(self) -> None:
        """Запустить сервисы runtime пользователя: без сокета, файлов обнаружения, веба и нод."""
        from core.errors import DataLocked

        if not self.tenant or self.system is None:
            raise RuntimeError("start_tenant вызывается только у runtime пользователя")
        if not self._lock.acquire():
            raise DataLocked("Данные пользователя открыты другим ядром (программа работает без службы)")
        try:
            with context.bind(self.ctx):
                self._start_services()
                self.token = new_token()
                self.system.add_machine_listener(self._machine_changed)
                CtxThread(target=self._config_watch, name="core-config", daemon=True).start()
        except BaseException:
            self._lock.release()
            self.db.close()
            raise

    def _machine_changed(self, kind: str, details: dict) -> None:
        """Настройки службы изменились: пулы, Veyon и миниатюры этого runtime читают их заново."""
        if kind == "credentials" or self._shutdown_requested.is_set():
            return
        with context.bind(self.ctx):
            self._settings_changed("settings", dict(details))

    def stop_tenant(self) -> None:
        """Остановить runtime пользователя: клиенты отключаются, сервисы и пулы закрываются, база - тоже."""
        if self._shutdown_requested.is_set():
            return
        self._shutdown_requested.set()
        if self.system is not None:
            self.system.remove_machine_listener(self._machine_changed)
        with context.bind(self.ctx):
            self.hub.publish(EventType.CORE_SHUTDOWN, {})
            self.hub.close_all()
            self._stop_services()
        self._lock.release()
        self.db.close()

    def _start_broker(self) -> None:
        """Точка входа брокера (unix-сокет или именованный канал): без неё службу видят только администраторы."""
        if os.environ.get("DNO_BROKER", "").strip() == "0":
            return
        try:
            from core.service.broker import Broker

            if os.name == "nt":
                from core.service.broker_win import WindowsBrokerServer as Server
            else:
                from core.service.broker_posix import PosixBrokerServer as Server
            server = Server(Broker(self.tenants, endpoint=lambda: (self.host, self._port)))
            server.start()
            self.broker_server = server
        except Exception:  # noqa: BLE001 - служба работает и без брокера, пользователи уходят на своё ядро
            log.exception("Брокер службы не запущен")

    def on_started(self) -> None:
        """Вызывается из lifespan: приложение готово, можно сообщить клиентам адрес."""
        discovery = Discovery(
            instance_id=self.instance_id,
            pid=os.getpid(),
            host=self.host,
            port=self._port,
            api_version=API_VERSION,
            version=self.version,
            started_at=self.started_at,
        )
        write_private_file(
            paths.discovery_file(self.base), json.dumps(discovery.model_dump(), indent=2)
        )
        log.info(
            "Ядро %s запущено: %s:%s, данные %s", self.version, self.host, self._port, self.base
        )

    # --- Завершение -------------------------------------------------------------

    def request_shutdown(self, delay: float = 0.0) -> None:
        """Остановить ядро; безопасно из любого потока и повторно."""
        if self.tenant:
            # Процесс принадлежит службе: runtime пользователя только просит выгрузить его.
            callback = self.unload_callback
            if callback is not None:
                CtxThread(target=callback, args=(self,), name="tenant-unload", daemon=True).start()
            return
        if self._shutdown_requested.is_set():
            return
        self._shutdown_requested.set()

        def stop() -> None:
            if delay:
                time.sleep(delay)
            log.info("Завершение ядра")
            self.hub.publish(EventType.CORE_SHUTDOWN, {})
            self.hub.close_all()
            server = self._server
            if server is not None:
                server.should_exit = True

        CtxThread(target=stop, name="core-shutdown", daemon=True).start()

    def _idle_watch(self) -> None:
        limit = float(self.exit_when_idle or 0)
        while not self._shutdown_requested.wait(1.0):
            idle = self.hub.idle_seconds()
            # Пока идёт запись камер или трансляции, ядро не завершается по простою.
            if (idle is not None and idle >= limit and not self.cameras.has_active()
                    and not self.local_recording.has_active()):
                log.info("Нет клиентов %.0f с, ядро завершается", idle)
                self.request_shutdown()
                return

    def _config_watch(self) -> None:
        """Файл config.conf правят и вручную: изменения применяются без перезапуска ядра."""
        while not self._shutdown_requested.wait(2.0):
            try:
                keys = self.settings_store.external_changes()
                if keys:
                    log.info("config.conf изменён вручную: %s", ", ".join(keys))
                    self._settings_changed("settings", {"keys": keys})
            except Exception:  # noqa: BLE001 - наблюдатель не должен падать от одной ошибки
                log.exception("Ошибка применения config.conf")

    def _owner_watch(self) -> None:
        """Ядро программы: завершиться, когда завершились все её процессы (выход или падение)."""
        while not self._shutdown_requested.wait(1.0):
            if not self.owners.alive():
                log.info("Программа, запустившая ядро, завершилась: ядро завершается")
                self.request_shutdown()
                return

    def instance_info(self) -> dict:
        """Кто держит порт веб-сервера или ноды (ответ соседним ядрам по loopback)."""
        import getpass

        try:
            user = getpass.getuser()
        except Exception:  # noqa: BLE001 - имя пользователя не обязательно
            user = ""
        return {"app": "dno-tool", "storage": self.storage_kind, "service": self.service_mode, "user": user}

    def _create_web_app(self):
        from core.web.app import create_web_app

        return create_web_app(self)

    def _diagnostics_veyon_key(self) -> str | None:
        """Закрытый ключ Veyon для рукопожатия диагностики (нет ключа или мост выключен - None)."""
        section = self.settings_store.document().get("veyon")
        if isinstance(section, dict) and section.get("rfb_bridge_enabled", True) is False:
            return None
        return self.veyon.find_key_file(self.settings_store.veyon_settings()["key_name"])

    def _stop_services(self) -> None:
        if self.broker_server is not None:
            self.broker_server.stop()
        if self.tenants is not None:
            # Runtime пользователей закрываются раньше общих сервисов службы.
            self.tenants.stop_all()
        self.jobs.stop()
        self.features.stop()
        self.scanner.stop()
        self.sftp.stop()
        self.setup_install.stop()
        if not self.tenant:
            # Веб и ноды принадлежат системному runtime: пользовательский их не останавливает.
            self.web.stop()
            self.node_clients.stop()
            self.node_server.stop()
            self.agent_server.stop()
            self.agents.stop()
            self.recovery_listener.stop()
        self.device_info.stop()
        self.updates.stop()
        self.polkit.stop()
        self.kde.stop()
        self.recording.stop()
        self.local_recording.shutdown()
        self.pinger.stop_all()
        self.diagnostics.stop()
        self.snapshots.stop()
        self.clone.stop()
        self.partitions.stop()
        self.cameras.shutdown()
        self.media_diagnostics.stop()
        self.topology.stop()
        if self.host_info is not None:
            self.host_info.stop()
        if self.thumbnail_scheduler is not None:
            self.thumbnail_scheduler.stop()
        if self.thumbnails is not None:
            self.thumbnails.shutdown()
        self.veyon.shutdown()
        if self.status is not None:
            self.status.stop()
        if self._prober is not None:
            self._prober.close()

    def _remove_runtime_files(self) -> None:
        """Удалить файл обнаружения и токен, только если они ещё наши."""
        discovery = paths.discovery_file(self.base)
        try:
            data = json.loads(discovery.read_text(encoding="utf-8"))
            ours = data.get("instance_id") == self.instance_id
        except (OSError, ValueError):
            ours = False
        if ours:
            for path in (discovery, paths.token_file(self.base)):
                try:
                    path.unlink()
                except OSError:
                    pass

    # --- Хранилище ------------------------------------------------------------------

    def storage_info(self, owner: session_user.SessionUser | None = None) -> dict:
        """Сведения о месте хранения для окна «Хранение данных» и строки состояния."""
        database = paths.database_file(self.base)
        try:
            size = database.stat().st_size
        except OSError:
            size = 0
        return {
            "kind": self.storage_kind,
            "path": str(self.base),
            "database": str(database),
            "size": size,
            "has_data": self.has_user_data(),
            "error": self.db.error or "",
            "user_dir": str(session_user.user_data_dir(owner)),
            "system_dir": str(paths.system_dir()),
            # Переносная сборка Windows: одна папка данных рядом с программой, выбора места хранения нет.
            "portable": paths.portable_build(),
            # Можно ли выбрать системные данные (права администратора у ядра и клиента).
            "can_use_system": self._can_use_system(),
            "choice": self._storage_choice(),
        }

    @staticmethod
    def _can_use_system() -> bool:
        from core.storage.location import is_admin

        return not paths.portable_build() and is_admin()

    @staticmethod
    def _storage_choice() -> str:
        from core.storage.location import choice

        return choice()

    def set_storage_mode(self, kind: str, copy: str, owner: session_user.SessionUser | None = None,
                         client_id: str | None = None) -> dict:
        """Переключить место хранения: копирование, запись выбора, завершение ядра.

        Клиент после события storage.mode_changed запускается заново с новым хранилищем. Служба при
        этом не останавливается: её системный runtime обслуживает и других пользователей, а выбор
        места хранения - дело одной программы (в событии её client_id, остальные клиенты службы
        его игнорируют). Ядро программы и runtime пользователя завершаются или выгружаются.
        """
        from core.storage import location, transfer

        if paths.portable_build():
            raise Invalid("В переносной сборке данные всегда хранятся в папке программы")
        if kind == location.SYSTEM:
            ok, reason = location.system_access()
            if not ok:
                raise Invalid(reason)
        target = location.base_for(kind, owner)
        report: list[str] = []
        if kind == self.storage_kind and target == self.base:
            return {"kind": kind, "changed": False, "report": []}
        if copy in ("copy", "replace"):
            report = transfer.copy_storage(self.db, target, replace=copy == "replace", tls_key=not self.tenant)
            if kind == location.USER:
                # Ядро от root записало данные в профиль пользователя: они принадлежат ему.
                session_user.chown_tree(target, owner)
        elif kind == location.SYSTEM:
            location.protect_system_dir(target)
        with session_user.as_user(owner):
            location.write_choice(kind, owner)
        event: dict = {"kind": kind, "path": str(target)}
        keeps_running = self.service_mode and not self.tenant
        if keeps_running and client_id:
            event["client_id"] = client_id
        self.hub.publish(EventType.STORAGE_MODE_CHANGED, event)
        if not keeps_running:
            self.request_shutdown(delay=0.5)
        return {"kind": kind, "changed": True, "report": report}

    # --- Ключи SSH ------------------------------------------------------------------

    def _configure_keys(self) -> None:
        """Источник ключей: хранилище ключей ядра (таблица ssh_keys) у системных данных,
        иначе ~/.ssh пользователя."""
        from core.services import ssh_keys
        from core.storage.key_store import CoreKeyStore

        override = os.environ.get("DNO_SSH_DIR", "").strip()
        if self.tenant:
            # Каталог ~/.ssh пользователя службы (у процесса root свой HOME).
            directory = Path(override) if override else session_user.home_of(self.identity) / ".ssh"
            ssh_keys.configure(directory, default_choice=self._ssh_default_key)
        elif self.storage_kind == "system" and not override:
            ssh_keys.configure(paths.system_keys_dir(self.base), core_store=CoreKeyStore(self.db))
        else:
            ssh_keys.configure(None, default_choice=self._ssh_default_key)

    def _ssh_default_key(self) -> str:
        """Ключ SSH пользователя по умолчанию: параметр default_key раздела ssh в config.conf."""
        section = self.settings_store.document().get("ssh")
        return str(section.get("default_key") or "") if isinstance(section, dict) else ""

    def set_default_key(self, name: str) -> dict:
        """Выбрать ключ по умолчанию текущего источника ключей."""
        from core.services import ssh_keys

        name = ssh_keys._safe_name(name)  # noqa: SLF001
        if ssh_keys.uses_core_store():
            if not ssh_keys.core_store().set_default(name):
                raise NotFound(f"Нет закрытого ключа «{name}»")
            return {"default": name}
        if not (ssh_keys.ssh_dir() / name).is_file():
            raise NotFound(f"Нет закрытого ключа «{name}»")
        section = self.settings_store.document().get("ssh")
        section = dict(section) if isinstance(section, dict) else {}
        section["default_key"] = name
        self.settings_store.replace_section("ssh", section, "ssh")
        return {"default": name}

    def import_core_key(self, name: str, private: str) -> dict:
        """Ключ пользователя -> хранилище ключей ядра (только у ядра системных данных);
        первый ключ становится ключом по умолчанию."""
        from core.services import ssh_keys

        if not ssh_keys.uses_core_store():
            raise Invalid("Хранилище ключей ядра есть только при работе с системными данными")
        info = ssh_keys.store_private(name, private)
        self.hub.publish(EventType.CORE_KEYS_CHANGED, {})
        return info

    def core_keys(self) -> dict:
        from core.services import ssh_keys

        if not ssh_keys.uses_core_store():
            return {"available": False, "keys": [], "default": ""}
        keys = ssh_keys.scan_keys()
        default = next((key["name"] for key in keys if key["is_default"]), "")
        return {"available": True, "keys": keys, "default": default, "path": str(ssh_keys.ssh_dir())}

    def migration_defaults(self, owner: session_user.SessionUser | None = None, client_home: str | None = None) -> dict:
        """Источник «Миграции» по умолчанию: каталог dno-tool (`~/.dno-tool` пользователя клиента)."""
        user = session_user.legacy_data_dir(owner, client_home)
        legacy = any(path.is_file() for path in (paths.legacy_settings_file(user), paths.legacy_hosts_file(user),
                                                  paths.legacy_commands_file(user)))
        return {"source": str(user), "legacy_found": legacy, "has_data": self.has_user_data()}

    def has_user_data(self) -> bool:
        """В хранилище есть данные человека: хосты или задачи (настройки ядро создаёт само)."""
        return bool(self.store.export_file_data()) or bool(self.commands.snapshot()["tasks"])

    def reload_all_data(self) -> None:
        """Данные базы изменены переносом или импортом: перечитать всё и сообщить клиентам."""
        self.settings_store.reload()
        self.store.reload()
        self.commands.reload()
        self._toolbar_changed()
        for scope in ("hosts", "cameras"):
            self.hub.publish(EventType.CREDENTIALS_CHANGED, {"scope": scope})
        self._settings_changed("settings", {"keys": sorted(self.settings_store.document())})
        self.cameras.reload()
        self.node_clients.sync()
        self.hub.publish(EventType.CORE_KEYS_CHANGED, {})
        self.storage.reloaded()
        self.hub.publish(EventType.STORAGE_RELOADED, {})

    def _clone_host(self, iid: str) -> dict:
        """Хост для клонирования: из списка или хост ручного сеанса Recovery (восстановление с его консоли)."""
        return self.partitions.manual_host(iid) or self.store.get(iid)

    def _all_runtimes(self) -> "list[CoreRuntime]":
        """Этот runtime и открытые runtime пользователей службы."""
        runtimes = [self]
        if self.tenants is not None:
            from core.service.tenants import READY

            runtimes += [t.runtime for t in self.tenants.tenants() if t.state == READY and t.runtime is not None]
        return runtimes

    def _check_tls_key_change(self) -> None:
        """Ключ TLS ядра не меняется, пока он нужен идущей работе с хостом (у любого пользователя службы)."""
        names: list[str] = []
        for runtime in self._all_runtimes():
            with context.bind(runtime.ctx):
                for iid in runtime.partitions.tls_key_hosts():
                    try:
                        name = str(runtime._clone_host(iid).get("name") or iid)
                    except NotFound:
                        name = iid
                    names.append(name)
        if names:
            shown = ", ".join(names[:5]) + (f" и ещё {len(names) - 5}" if len(names) > 5 else "")
            raise Busy("Ключ TLS ядра сейчас изменить нельзя: на хостах открыт DNO Recovery, идёт его задание или "
                       f"установка системы ({shown}). Завершите работу с ними и повторите.")

    def _accept_recovery(self, status: dict, peer: str, sock, reader) -> None:
        """Recovery подключился к слушателю: если этот хост ждёт оператор (системный runtime или пользователь
        службы) - соединение его сеансу; Recovery задания или хост списка, узнанный по признакам машины, -
        сеанс у этого хоста; иначе ручной сеанс системного runtime (консоль хоста ведёт сама)."""
        runtimes = self._all_runtimes()
        for runtime in runtimes:
            with context.bind(runtime.ctx):
                if runtime.partitions.claim_recovery(status, peer, sock, reader):
                    return
        # Recovery задания или узнанный по признакам машины хост списка: сеанс у хоста.
        for runtime in runtimes:
            with context.bind(runtime.ctx):
                if runtime.partitions.accept_known(status, peer, sock, reader):
                    return
        self.partitions.accept_manual(status, peer, sock, reader)

    # --- События хранилища --------------------------------------------------------

    def _hosts_changed(self, revision: int, action: str, details: dict) -> None:
        self.hub.publish(
            EventType.HOSTS_CHANGED, {"revision": revision, "action": action, **details}
        )
        self._sync_status()
        if self.thumbnail_scheduler is not None:
            self.thumbnail_scheduler.hosts_changed()
        if not self.tenant and action in ("host_deleted", "folder_deleted", "tree_replaced", "reloaded"):
            # Удаление хоста отвязывает агента (ON DELETE SET NULL): окно агентов перечитывает список.
            self.agents.hosts_changed()

    def _credentials_changed(self, scope: str, details: dict) -> None:
        self.hub.publish(EventType.CREDENTIALS_CHANGED, details)
        if scope == "cameras" and getattr(self, "cameras", None) is not None:
            self.cameras.reload()

    def _settings_changed(self, kind: str, details: dict) -> None:
        """Настройки изменены через API: событие клиентам, новые интервалы проверок сразу."""
        if kind == "credentials":
            self.hub.publish(EventType.CREDENTIALS_CHANGED, details)
            return
        self.hub.publish(EventType.SETTINGS_CHANGED, details)
        if not self.tenant:
            self._apply_log_settings()
            keys = details.get("keys") or []
            if TLS_SECTION in keys:
                # Экраны, настроенные на этот ключ раньше, снова принимают TLS: отметки «без TLS» устарели.
                screen.forget_plain()
            if {"recovery", TLS_SECTION} & set(keys) and os.environ.get(NO_RECOVERY_LISTENER_ENV, "") != "1":
                # Потоки приёма принадлежат этому runtime, даже если ключ меняет администратор у данных пользователя.
                with context.bind(self.ctx):
                    self.recovery_listener.apply_settings()
        if not self.tenant and self._machine_listeners:
            # Параметры машины изменены: пользовательские runtime применяют их у себя.
            for listener in list(self._machine_listeners):
                try:
                    listener(kind, details)
                except Exception:  # noqa: BLE001 - один runtime не мешает остальным
                    log.exception("Ошибка применения настроек службы в runtime пользователя")
        if "camera" in (details.get("keys") or []):
            self.cameras.reload()
            return
        self.settings = settings_from_document(self.settings_store.document())
        # Лимиты потоков применяются сразу: пулы меняют размер без перезапуска ядра.
        if self._prober is not None:
            self._prober.set_max_inflight(effective_max_inflight(self.settings.thread_count))
        if self.status is not None:
            self.status.update_settings(self.settings)
        self._sync_status()
        document = self.settings_store.document()
        self.veyon.configure(document)
        if self.thumbnails is not None and self.thumbnail_scheduler is not None:
            self.thumbnails.configure(document)
            self.thumbnail_scheduler.settings_changed()

    def _apply_log_settings(self) -> None:
        """Уровни журнала процесса из раздела [log]: журнал общий, его задаёт runtime-владелец процесса."""
        try:
            logging_setup.apply_settings(self.settings_store.ui_settings().get("log"))
        except Exception:  # noqa: BLE001 - журнал не мешает работе ядра
            log.exception("Журнал: настройки не применены")

    # --- Сведения о хостах -----------------------------------------------------------

    @property
    def _query_info(self) -> bool:
        """Хотя бы одной программе нужны сведения о хостах при каждом пинге «в сети»."""
        with self._clients_lock:
            return bool(self._info_clients)

    def _info_fields(self) -> list[str]:
        """Поля подсказки подписанных программ: объединение в порядке подписки."""
        with self._clients_lock:
            lists = list(self._info_clients.values())
        return list(dict.fromkeys(key for fields in lists for key in fields))

    def set_host_info_subscription(self, client_id: str, enabled: bool, fields: list[str] | None = None) -> None:
        """Программа просит (или перестаёт просить) собирать сведения о хостах при пинге.

        Решение принимает программа (её параметр «Запрашивать сведения при пинге» лежит в профиле
        пользователя), а не каталог данных ядра: у ядра с системными данными он иначе был бы чужим.
        fields - живые поля подсказки хоста, которые выбрала программа: их запрашивают у ноды и показывает веб.
        Подписка снимается вместе с потоком событий программы. Первая включившая программа сразу
        запускает сбор по хостам, которые уже в сети."""
        with self._clients_lock:
            was = bool(self._info_clients)
            if enabled:
                self._info_clients[client_id] = list(fields or [])
            else:
                self._info_clients.pop(client_id, None)
            now = bool(self._info_clients)
        if now and not was and self.host_info is not None and self.status is not None:
            for entry in self.status.snapshot():
                if entry.get("online") is True:
                    self.host_info.request(entry["iid"], max_age=self._info_max_age())

    def _info_max_age(self) -> float:
        """Возраст сведений чуть меньше интервала пинга: каждый пинг «в сети» их обновляет."""
        return max(1.0, float(self.settings.ping_interval or 10) - 1.0)

    def _host_ping_result(self, iid: str, online: bool) -> None:
        """Результат пинга (поток пробера): сбор сведений или их сброс."""
        if self.host_info is None:
            return
        if online and self._query_info:
            self.host_info.request(iid, max_age=self._info_max_age())
        elif not online:
            self.host_info.invalidate(iid)

    def _commands_changed(self, revision: int) -> None:
        self.hub.publish(EventType.COMMANDS_CHANGED, {"revision": revision})

    def _toolbar_changed(self) -> None:
        """Панели изменены: клиент перечитывает GET /custom-toolbar по этому событию."""
        self.hub.publish(EventType.SETTINGS_CHANGED, {"keys": ["custom_toolbar"]})

    # --- Подписки клиентов --------------------------------------------------------

    def client_stream_opened(self, client_id: str, pid: int | None = None) -> None:
        if pid and self.mode == "owned":
            # Ещё одна программа работает с этим ядром: оно живёт, пока жива любая из них.
            self.owners.add(pid)
        with self._clients_lock:
            self._client_streams[client_id] = self._client_streams.get(client_id, 0) + 1

    def client_stream_closed(self, client_id: str) -> None:
        """Последний поток клиента закрыт: его подписки снимаются."""
        with self._clients_lock:
            left = self._client_streams.get(client_id, 0) - 1
            if left > 0:
                self._client_streams[client_id] = left
                return
            self._client_streams.pop(client_id, None)
            self._info_clients.pop(client_id, None)
            dropped = self._subscriptions.pop(client_id, None) is not None
        if dropped:
            self._sync_status()
        if self.thumbnail_scheduler is not None:
            self.thumbnail_scheduler.drop_client(client_id)
        self.node_clients.drop_client(client_id)
        # Окна Veyon, скан и сеансы обмена файлами клиента завершаются вместе с ним.
        self.veyon.stop_owner(client_id)
        from core.commands.local_delegate import delegate

        hub = delegate()
        if hub is not None:
            hub.client_gone(client_id)
        self.scanner.cancel_client(client_id)
        self.sftp.close_client(client_id)
        self.setup_install.cancel_client(client_id)
        self.device_info.release_client(client_id)
        self.polkit.cancel_client(client_id)
        self.kde.close_client(client_id)
        self.recording.close_client(client_id)
        self.pinger.close_client(client_id)
        self.diagnostics.cancel_client(client_id)
        self.snapshots.cancel_client(client_id)
        self.clone.client_gone(client_id)
        self.partitions.client_gone(client_id)
        self.topology.cancel_client(client_id)
        self.updates.cancel_client(client_id)

    def _execution_threads(self) -> int:
        section = self.settings_store.ui_settings().get("execution") or {}
        return int(section.get("thread_count") or 8)

    def has_stream(self, client_id: str) -> bool:
        with self._clients_lock:
            return self._client_streams.get(client_id, 0) > 0

    def set_status_subscription(self, client_id: str, iids: list[str]) -> int:
        """Заменить набор проверяемых хостов клиента; вернуть число подписанных.

        Хосты нод (составной iid) проверяет их нода, статусы приходят тем же событием."""
        remote = self.node_clients.set_status_subscription(client_id, iids)
        local = {iid for iid in iids if split_host_ref(iid)[0] is None}
        with self._clients_lock:
            self._subscriptions[client_id] = local
        self._sync_status()
        return len(local) + remote

    def _nodes_changed(self, event_type: str, data: dict) -> None:
        """Изменились записи или показ нод: событие клиентам и пересинхронизация подключений."""
        self.hub.publish(event_type, data)
        if data.get("type") in ("added", "updated", "deleted", "show_in_tree", "master_key"):
            clients = getattr(self, "node_clients", None)
            if clients is not None:
                clients.sync()

    def status_subscription(self, client_id: str) -> set[str]:
        """Хосты, статусы которых проверяются для клиента."""
        with self._clients_lock:
            return set(self._subscriptions.get(client_id, ()))

    def set_thumbnail_subscription(self, client_id: str, iids: list[str], icon_width: int) -> int:
        """Заменить хосты миниатюр клиента и ширину плитки; вернуть число хостов (кадры хостов нод
        снимает их нода)."""
        remote = self.node_clients.set_thumbnail_subscription(client_id, iids, icon_width)
        if self.thumbnail_scheduler is None:
            return remote
        local = [iid for iid in iids if split_host_ref(iid)[0] is None]
        return self.thumbnail_scheduler.set_subscription(client_id, local, icon_width) + remote

    def request_host_info(self, iid: str, *, force: bool = False, max_age: float | None = None) -> bool:
        """Запустить сбор сведений; хост ноды спрашивается у неё (поля - выбор клиента)."""
        if self.host_info is None:
            return False
        if split_host_ref(iid)[0] is None:
            return self.host_info.request(iid, force=force, max_age=max_age)
        client, host_iid, _host = self.node_clients.resolve(iid)
        if client is None or not self.host_info.begin_external(iid, max_age=max_age, force=force):
            return False

        def fetch() -> None:
            from urllib.parse import quote

            try:
                # Отметка записи на хосте нужна всегда, не только в выбранных полях подсказки.
                fields = ",".join(dict.fromkeys([*self.host_info.enabled_fields(), "recording"]))
                response = client.request("GET", f"/api/node/host_info/{quote(host_iid, safe='')}?fields={fields}",
                                          timeout=20)
                body = response.json() if response.status_code == 200 else {}
                if body.get("ok"):
                    self.host_info.finish_external(iid, body.get("fields") or {}, "")
                else:
                    self.host_info.finish_external(iid, None, str(body.get("reason") or f"HTTP {response.status_code}"))
            except Exception as error:  # noqa: BLE001 - причина уходит в событие
                self.host_info.finish_external(iid, None, str(error) or type(error).__name__)

        CtxThread(target=fetch, name="node-host-info", daemon=True).start()
        return True

    def _node_host_online(self, ref: str) -> None:
        """Хост ноды стал доступен: сведения запрашиваются, если включён «Запрашивать сведения при пинге»."""
        if self._query_info:
            self.request_host_info(ref, max_age=self._info_max_age())

    def _sync_status(self) -> None:
        if self.status is None:
            return
        # Для кого проверяется хост (подпись в мониторе ресурсов): программа, страницы веба
        # (клиенты "web:<поток>") или подключённые ноды ("node:<сессия>"); хост, нужный нескольким,
        # подписывается по старшему: программа, затем веб, затем ноды.
        rank = {"application": 3, "web": 2, "nodes": 1}
        sources: dict[str, str] = {}
        with self._clients_lock:
            for client_id, iids in self._subscriptions.items():
                source = ("nodes" if client_id.startswith("node:")
                          else "web" if client_id.startswith("web:") else "application")
                for iid in iids:
                    if rank[source] > rank.get(sources.get(iid, ""), 0):
                        sources[iid] = source
        self.status.sync([h for h in self.store.hosts() if h.get("iid") in sources], sources)
