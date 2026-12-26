"""Модели запросов и ответов API (pydantic).

Модели запросов отклоняют неизвестные поля. Исключение: словарь хоста, его поля
хранятся как есть ради совместимости с hosts.json dno-tool.
"""

from __future__ import annotations

from typing import Annotated, Any, Literal, Union

from pydantic import BaseModel, ConfigDict, Field


class StrictModel(BaseModel):
    model_config = ConfigDict(extra="forbid")


# --- Система ---------------------------------------------------------------


class Health(StrictModel):
    status: Literal["ok"] = "ok"
    api_version: int
    version: str
    instance_id: str
    # Как запущено ядро: service (служба), owned (программой на время её работы), standalone.
    mode: str = ""
    # Место хранения: user или system.
    storage: str = ""
    # Можно ли этому клиенту менять параметры машины, веб, ноды и службу (пользователь службы - нет).
    machine_rights: bool = True


class SystemInfo(StrictModel):
    version: str
    api_version: int
    instance_id: str
    pid: int
    data_dir: str
    started_at: float
    capabilities: list[str]
    clients: int
    # Роль клиента: admin или user (пользовательский runtime службы).
    principal: str = "admin"


class Discovery(StrictModel):
    """Содержимое run/core.json."""

    instance_id: str
    pid: int
    host: str
    port: int
    api_version: int
    version: str
    started_at: float


class ErrorInfo(BaseModel):
    """Ошибка API; дополнительные поля зависят от кода (у `conflict` - `revision`)."""

    model_config = ConfigDict(extra="allow")

    code: str
    message: str


class ErrorBody(StrictModel):
    error: ErrorInfo


# --- События ---------------------------------------------------------------


class EventType:
    HELLO = "hello"
    RESYNC = "resync"
    HOSTS_CHANGED = "hosts.changed"
    STATUS_CHANGED = "status.changed"
    SETTINGS_CHANGED = "settings.changed"
    CREDENTIALS_CHANGED = "credentials.changed"
    COMMANDS_CHANGED = "commands.changed"
    JOB_STARTED = "job.started"
    JOB_HOST = "job.host"
    JOB_OUTPUT = "job.output"
    JOB_RESULT = "job.result"
    JOB_FINISHED = "job.finished"
    THUMBNAIL_FRAME = "thumbnail.frame"
    FEATURE_RESULT = "feature.result"
    CORE_SHUTDOWN = "core.shutdown"
    # Данные инструментов (core/storage/tooldata.py): {namespace, keys}.
    STORAGE_CHANGED = "storage.changed"
    # Место хранения переключено: ядро завершается, клиент подключается заново.
    STORAGE_MODE_CHANGED = "storage.mode_changed"
    # Данные перенесены (миграция, импорт): клиент перечитывает всё.
    STORAGE_RELOADED = "storage.reloaded"
    # Хранилище ключей ядра изменилось.
    CORE_KEYS_CHANGED = "core_keys.changed"
    # Состояние службы ядра изменилось (установка, запуск, остановка).
    DAEMON_STATE = "daemon.state"


class Event(StrictModel):
    seq: int
    type: str
    ts: float
    data: dict[str, Any] = Field(default_factory=dict)


# Код закрытия WebSocket, когда клиент не успевает читать события.
WS_CLOSE_OVERFLOW = 4008

# Заголовок с идентификатором клиента (случайный на запуск клиента): к нему
# привязаны подписки, они снимаются с закрытием последнего потока событий.
CLIENT_ID_HEADER = "X-Client-Id"
# PID программы в потоке событий: ядро программы живёт, пока жив любой подключившийся клиент.
CLIENT_PID_HEADER = "X-Client-Pid"


# --- Дерево хостов ---------------------------------------------------------


class HostNode(StrictModel):
    kind: Literal["host"]
    host: dict[str, Any]


class FolderNode(StrictModel):
    kind: Literal["folder"]
    name: str
    children: list["TreeNode"] = Field(default_factory=list)


TreeNode = Annotated[Union[HostNode, FolderNode], Field(discriminator="kind")]
FolderNode.model_rebuild()


class HostsSnapshot(StrictModel):
    revision: int
    tree: list[dict[str, Any]]


class HostCreate(StrictModel):
    folder: list[str] = Field(default_factory=list)
    host: dict[str, Any]
    expected_revision: int | None = None


class HostPatch(StrictModel):
    """Поля для изменения; значение None удаляет необязательное поле."""

    fields: dict[str, Any]
    expected_revision: int | None = None


class HostMove(StrictModel):
    folder: list[str]
    expected_revision: int | None = None


class HostResult(StrictModel):
    revision: int
    host: dict[str, Any]


class FolderCreate(StrictModel):
    path: list[str] = Field(min_length=1)
    expected_revision: int | None = None


class FolderRename(StrictModel):
    path: list[str] = Field(min_length=1)
    name: str
    expected_revision: int | None = None


class TreeReplace(StrictModel):
    tree: list[TreeNode]
    expected_revision: int | None = None


class RevisionResult(StrictModel):
    revision: int


# --- Статусы ---------------------------------------------------------------


class StatusEntry(StrictModel):
    iid: str
    online: bool | None
    checked_at: float | None = None


class StatusSnapshot(StrictModel):
    items: list[StatusEntry]


class StatusSubscription(StrictModel):
    """Хосты, отмеченные в дереве клиента: ядро проверяет объединение подписок."""

    iids: list[str]


class HostInfoSubscription(StrictModel):
    """Нужны ли программе сведения о хостах при пинге (её параметр, у ядра не хранится)."""

    enabled: bool
    # Живые поля подсказки хоста (user, uptime, ...): их запрашивают у ноды и показывает веб-интерфейс.
    fields: list[str] = []


class StatusCheck(StrictModel):
    """Проверить сейчас; пустой список или None означает все хосты."""

    iids: list[str] | None = None


# --- Настройки и учётные данные (этап A2) ---------------------------------------


class CredentialInput(StrictModel):
    """Учётные данные для записи: secret отсутствует или «********» - прежний, "" - очистить."""

    iid: str | None = None
    name: str = ""
    login: str = ""
    secret: str | None = None


class CredentialsUpdate(StrictModel):
    """Замена набора области (items) и/или записи по умолчанию (default_iid, "" - снять)."""

    items: list[CredentialInput] | None = None
    default_iid: str | None = None


class HostsImport(StrictModel):
    """Содержимое файла списка хостов (формат hosts.json) или comp-cab-setup."""

    content: str
    expected_revision: int | None = None


class SshKeyGenerate(StrictModel):
    key_type: Literal["ed25519", "rsa", "ecdsa"] = "ed25519"


class SshKeyExport(StrictModel):
    # Без пути архив возвращается содержимым (base64), файл сохраняет клиент.
    path: str | None = None


class SshKeyImport(StrictModel):
    path: str
    name: str | None = None


class KnownHostEntry(StrictModel):
    host: str
    type: str
    key: str


class KnownHostsUpdate(StrictModel):
    entries: list[KnownHostEntry]


# --- Задачи и задания (этап B) ------------------------------------------------


class JobStart(StrictModel):
    """Запуск задачи на хостах: задача целиком (из списка, своя команда, панель)."""

    task: dict[str, Any]
    hosts: list[str] = Field(min_length=1)
    params: dict[str, Any] | None = None
    # Идентификатор задания задаёт клиент: события могут прийти раньше ответа.
    job_id: str | None = Field(default=None, max_length=64)


class JobInput(StrictModel):
    iid: str
    text: str = Field(max_length=65536)


class CommandsReplace(StrictModel):
    tasks: list[Any]
    expected_revision: int | None = None


class CustomToolbarUpdate(StrictModel):
    """Пользовательские панели: список панелей с кнопками задач."""

    panels: list[Any]


class CommandsImport(StrictModel):
    """Импорт задач: содержимое файла и режим; existing - черновик редактора."""

    content: str
    mode: Literal["merge", "replace"] = "merge"
    resolution: dict[str, str] | None = None
    existing: list[Any] | None = None
    # Имя файла для текста ошибки («<файл>: ошибка JSON ...»).
    source: str = ""


# Предел текста разбора и подсветки: защита от случайной огромной вставки. Окно Ansible само
# ограничивает YAML 1 000 000 символов (MAX_YAML_CHARS) и сообщает об этом.
MAX_TEXT_REQUEST_CHARS = 4_000_000


class AnsibleOptions(StrictModel):
    """Настройки преобразования Ansible (ImportOptions, панель окна импорта)."""

    privileges: str = "playbook"
    soften_errors: bool = True
    when_mode: str = "inline"
    single_task: bool = True
    host_facts: bool = True
    comments: bool = True
    handlers: bool = True
    unknown_modules: str = "skip"
    stage_dir: str = "/tmp"
    register_mode: str = "comment"
    normalize_dnf4: bool = True


class AnsibleParse(StrictModel):
    """Разбор YAML playbook или списка tasks; base_dir - каталог локальных файлов клиента."""

    text: str = Field(max_length=MAX_TEXT_REQUEST_CHARS)
    base_dir: str = ""
    options: AnsibleOptions = Field(default_factory=AnsibleOptions)


class TextHighlight(StrictModel):
    """Лексическая подсветка текста редактора кода."""

    language: str
    text: str = Field(max_length=MAX_TEXT_REQUEST_CHARS)


# --- Миниатюры и VNC (этап C) ---------------------------------------------------


class ThumbnailSubscription(StrictModel):
    """Хосты списка клиента и ширина плитки: по ним ядро снимает миниатюры."""

    iids: list[str]
    icon_width: int = Field(ge=1, le=4096)


class ThumbnailSettingsUpdate(StrictModel):
    """Частичное изменение раздела thumbnails (группы resources и vnc - тоже частично)."""

    changes: dict[str, Any]


class VncSettingsUpdate(StrictModel):
    """Общие порт и пароль VNC; отсутствующее поле не меняется."""

    vnc_port: int | None = None
    vnc_password: str | None = None
    # Вход по паролю VNC у kmsvnc для сторонних клиентов (ядро входит по TLS без пароля).
    vnc_password_login: bool | None = None


class FeatureRun(StrictModel):
    """Функция хостов (панель или меню): имя, хосты, параметры, свой номер пакета."""

    feature: str = Field(min_length=1, max_length=64)
    iids: list[str] = Field(min_length=1, max_length=10000)
    args: dict[str, str] = Field(default_factory=dict)
    batch_id: str | None = Field(default=None, max_length=64)


class ScanStart(StrictModel):
    """Запуск сканера хостов; отсутствующие параметры - из настроек сканера."""

    range: str = Field(min_length=1, max_length=256)
    mode: str = "icmp"
    resolve_names: bool = True
    resolve_mac: bool = True
    classify: bool = True
    port_signatures: bool = True
    udp_probes: bool = True
    threads: int | None = Field(default=None, ge=1, le=128)
    ping_timeout_ms: int | None = Field(default=None, ge=100, le=10000)
    ping_backend: str | None = None
    # Список пар [порт, включён] в порядке показа.
    ports: list[Any] | None = None
    # Искать у найденных хостов видеопотоки; вход - учётные данные камер, пусто - без входа.
    streams: bool = False
    stream_credential_iid: str = Field(default="", max_length=64)


class ScannerSettingsUpdate(StrictModel):
    thread_count: int | None = None
    ping_timeout_ms: int | None = None
    ping_backend: str | None = None
    sort_column: int | None = None
    sort_order: int | None = None
    ports: list[Any] | None = None


class VeyonSettingsUpdate(StrictModel):
    """Настройки Veyon в settings.json; отсутствующее поле не меняется."""

    webapi_url: str | None = Field(default=None, max_length=1024)
    key_name: str | None = Field(default=None, max_length=128)
    transport: str | None = None
    webapi_connection_limit: int | None = None


class VeyonAdminOperation(StrictModel):
    """Операция окна «Настройки Veyon» (ключи, WebAPI, служба)."""

    op: str = Field(min_length=1, max_length=32)
    name: str | None = Field(default=None, max_length=128)
    type: str | None = Field(default=None, max_length=16)
    path: str | None = Field(default=None, max_length=4096)
    group: str | None = Field(default=None, max_length=256)
    enabled: bool | None = None
    port: int | None = Field(default=None, ge=1, le=65535)
    limit: int | None = None
    # false - не записывать результат в settings.json (черновик мастера настройки).
    persist: bool = True


class VeyonDiagnostics(StrictModel):
    webapi_url: str = Field(default="", max_length=1024)
    port: str = Field(default="", max_length=16)
    key_name: str = Field(default="", max_length=128)


class VeyonRemoteAccess(StrictModel):
    """Окно Veyon для хоста: просмотр или управление."""

    mode: str = Field(pattern="^(view|control)$")


class VncPassword(StrictModel):
    """Новый пароль VNC-сервера хоста."""

    password: str = Field(min_length=1, max_length=1024)


class VncScreens(StrictModel):
    """Размер кадра VNC: раскладка мониторов принимается, только если покрывает его."""

    width: int = Field(ge=1, le=65535)
    height: int = Field(ge=1, le=65535)


class SftpOpen(StrictModel):
    """Сеанс окна «Обмен файлами»: идентификатор задаёт окно, хост - запись дерева."""

    session_id: str = Field(min_length=1, max_length=64)
    iid: str = Field(min_length=1, max_length=64)


class SftpList(StrictModel):
    """Листинг каталога панели; новый листинг той же панели отменяет прежний."""

    path: str = Field(max_length=4096)
    remote: bool
    panel: str = Field(default="", max_length=32)


class SftpOperation(StrictModel):
    """Операция окна: transfer, delete, file или archive с параметрами вида."""

    op_id: str = Field(min_length=1, max_length=64)
    kind: str = Field(pattern="^(transfer|delete|file|archive)$")
    options: dict[str, Any] = Field(default_factory=dict)


class SftpConflictAnswer(StrictModel):
    """Ответ на вопрос «объект существует»."""

    decision: str = Field(pattern="^(replace|skip|cancel)$")
    apply_all: bool = False


class SftpTextLoad(StrictModel):
    path: str = Field(min_length=1, max_length=4096)


class SftpTextSave(StrictModel):
    """Запись файла: данные и снимок с сервера при загрузке (base64), force - без проверки."""

    path: str = Field(min_length=1, max_length=4096)
    data: str = Field(max_length=16 * 1024 * 1024)
    baseline: str = Field(default="", max_length=16 * 1024 * 1024)
    force: bool = False


class TerminalInput(StrictModel):
    data: str = Field(max_length=1024 * 1024)


class TerminalResize(StrictModel):
    cols: int = Field(ge=1, le=10000)
    rows: int = Field(ge=1, le=10000)

# --- Хранилище, данные инструментов, перенос данных -----------------------------------


class ToolDataPatch(StrictModel):
    """Изменение данных инструмента (или данных хоста) одной транзакцией: записать set, удалить delete.

    Секрет: {"$secret": "<текст>"} - сохранить защищённым, {"$secret": true} - оставить прежний.
    """

    set: dict[str, Any] = Field(default_factory=dict)
    delete: list[str] = Field(default_factory=list)


class MigrationScan(StrictModel):
    """Источник переноса: каталог dno-tool, каталог данных или файл data.db; пусто - ~/.dno-tool."""

    source: str = Field(default="", max_length=4096)


class MigrationRun(StrictModel):
    """Перенос: режим по видам данных (settings, hosts, commands); источник как у MigrationScan."""

    source: str = Field(default="", max_length=4096)
    modes: dict[str, str]
    # Разрешение конфликтов задач при слиянии (как у импорта задач).
    resolution: dict[str, str] | None = None


class StorageMode(StrictModel):
    """Переключение места хранения: копировать текущие данные, заменить данные цели."""

    kind: str = Field(pattern="^(user|system)$")
    # none - начать с данными цели как есть, copy - скопировать (цель пуста), replace - заменить.
    transfer: str = Field(default="none", pattern="^(none|copy|replace)$")


class StorageExport(StrictModel):
    sections: list[str] = Field(default_factory=list)
    # Пусто - без паролей; иначе пароли перешифровываются ключом из этого пароля.
    password: str = Field(default="", max_length=1024)


class StorageImport(StrictModel):
    content_base64: str = Field(min_length=1, max_length=400 * 1024 * 1024)
    password: str = Field(default="", max_length=1024)
    modes: dict[str, str] = Field(default_factory=dict)
    resolution: dict[str, str] | None = None


class TlsKeyImport(StrictModel):
    """Ключ TLS ядра из файла PEM (PKCS8, Ed25519); password - если файл защищён паролем."""

    content: str = Field(min_length=1, max_length=16 * 1024)
    password: str = Field(default="", max_length=1024)


class TlsKeyExport(StrictModel):
    # Файл ключа без пароля не отдаётся.
    password: str = Field(min_length=1, max_length=1024)


class SshKeyName(StrictModel):
    name: str = Field(min_length=1, max_length=200)


class SshKeyContent(StrictModel):
    """Ключ по содержимому: клиент сам читает файлы ~/.ssh пользователя."""

    name: str = Field(default="", max_length=200)
    private: str = Field(default="", max_length=64 * 1024)
    public: str = Field(default="", max_length=64 * 1024)


class DaemonAutostart(StrictModel):
    enabled: bool
