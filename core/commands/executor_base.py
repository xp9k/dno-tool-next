"""Базовый класс исполнителя команд и вспомогательные функции.

Предоставляет CredentialsResult dataclass, get_credentials() и BaseCommandExecutor
с общим интерфейсом для SSH/SFTP/local команд."""

import hashlib
import os
import threading
from abc import ABC, abstractmethod
from typing import Any, NamedTuple, Optional, Tuple

import paramiko
from core.commands.env import DEFAULT_COMMAND_TIMEOUT, config, resolve_credential
from core.commands.device import Device as DeviceModel
import logging

logger = logging.getLogger(__name__)

from core.services.ssh_keys import ssh_dir

_KEY_TYPE_NAMES = {
    "id_ed25519": "ssh-ed25519",
    "id_rsa": "ssh-rsa",
    "id_ecdsa": "ecdsa-sha2-nistp256",
}

_KEY_CLASSES = [
    paramiko.Ed25519Key,
    paramiko.RSAKey,
    paramiko.ECDSAKey,
]


def _detect_key_type(privkey_path: str) -> Optional[str]:
    """Определяет тип ключа по имени файла (без чтения файла)."""
    basename = os.path.basename(privkey_path)
    for prefix, type_name in _KEY_TYPE_NAMES.items():
        if basename == prefix or basename.startswith(prefix + "."):
            return type_name
    return None


# Загруженные ключи: (путь, хэш пароля) -> (признаки файла, PKey | None | текст отказа).
# Разбор RSA-ключа с проверкой занимает десятки миллисекунд под GIL, а ключ
# нужен каждому SSH-подключению: без кэша запуск задачи на сотне хостов
# занимал GIL на секунды, и интерфейс замирал.
_KEY_CACHE: dict[tuple[str, bytes], tuple[tuple[int, int, int], object]] = {}
_KEY_CACHE_LOCK = threading.Lock()


class _PasswordRequired(NamedTuple):
    """Кэшированный исход «ключ защищён паролем»."""

    message: str


def load_private_key(key_path: str, password: str = "") -> Optional[paramiko.PKey]:
    """Загружает закрытый SSH-ключ, автоматически определяя тип (Ed25519, RSA, ECDSA).

    Результат кэшируется до изменения файла (время изменения, размер, inode):
    одновременные подключения ждут одну загрузку, а не разбирают ключ каждое.
    Объект PKey общий для потоков, подпись через ключ cryptography безопасна.

    Args:
        key_path: Путь к файлу закрытого ключа.
        password: Пароль от ключа (пустая строка - без пароля).

    Returns:
        Объект PKey или None, если ключ не удалось загрузить.

    Raises:
        paramiko.PasswordRequiredException: если ключ защищён паролем.
    """
    try:
        info = os.stat(key_path)
    except OSError:
        return _load_private_key_uncached(key_path, password)
    stamp = (info.st_mtime_ns, info.st_size, info.st_ino)
    cache_key = (
        os.path.abspath(key_path),
        hashlib.sha256((password or "").encode("utf-8")).digest(),
    )
    with _KEY_CACHE_LOCK:
        cached = _KEY_CACHE.get(cache_key)
        if cached is None or cached[0] != stamp:
            try:
                result: object = _load_private_key_uncached(key_path, password)
            except paramiko.PasswordRequiredException as error:
                result = _PasswordRequired(str(error))
            _KEY_CACHE[cache_key] = (stamp, result)
        else:
            result = cached[1]
    if isinstance(result, _PasswordRequired):
        raise paramiko.PasswordRequiredException(result.message)
    return result  # type: ignore[return-value]


def _load_private_key_uncached(
    key_path: str, password: str = ""
) -> Optional[paramiko.PKey]:
    """Разобрать файл ключа без кэша, перебирая поддерживаемые типы."""
    for key_class in _KEY_CLASSES:
        try:
            return key_class.from_private_key_file(key_path, password)
        except paramiko.PasswordRequiredException:
            raise
        except Exception:
            continue
    return None


# Ключи из текста (хранилище ключей ядра): (хэш текста, хэш пароля) -> PKey | None | отказ.
_TEXT_KEY_CACHE: dict[tuple[bytes, bytes], object] = {}


def load_private_key_text(text: str, password: str = "") -> Optional[paramiko.PKey]:
    """Загружает закрытый SSH-ключ из текста (Ed25519, RSA, ECDSA) с кэшем по содержимому.

    Raises:
        paramiko.PasswordRequiredException: если ключ защищён паролем.
    """
    import io

    cache_key = (
        hashlib.sha256(text.encode("utf-8")).digest(),
        hashlib.sha256((password or "").encode("utf-8")).digest(),
    )
    with _KEY_CACHE_LOCK:
        if cache_key in _TEXT_KEY_CACHE:
            result = _TEXT_KEY_CACHE[cache_key]
        else:
            result = None
            for key_class in _KEY_CLASSES:
                try:
                    result = key_class.from_private_key(io.StringIO(text), password or None)
                    break
                except paramiko.PasswordRequiredException as error:
                    result = _PasswordRequired(str(error))
                    break
                except Exception:
                    continue
            _TEXT_KEY_CACHE[cache_key] = result
    if isinstance(result, _PasswordRequired):
        raise paramiko.PasswordRequiredException(result.message)
    return result  # type: ignore[return-value]


def get_default_key_path() -> str:
    """Возвращает путь к закрытому ключу по умолчанию.

    Выбранный ключ по умолчанию (core.services.ssh_keys), без выбора - первый из
    id_ed25519, id_rsa, id_ecdsa; если ни одного нет - id_ed25519.
    """
    from core.services.ssh_keys import default_key_path

    return str(default_key_path())


def _is_set(value: Optional[str]) -> bool:
    """Проверяет что значение установлено (не None и не пустая строка)"""
    return value is not None and value.strip() != ""


class CredentialsResult(NamedTuple):
    """Результат получения учётных данных"""

    username: str
    password: Optional[str]
    private_key: Optional[Any]  # paramiko.PKey


def get_credentials(
    device: DeviceModel, use_key: bool = True, key_path: Optional[str] = None
) -> CredentialsResult:
    """
    Получить учётные данные для SSH подключения.

    Приоритет параметров:
    1. Учётные данные хоста (device.credential_iid), иначе по умолчанию
    2. 'root' (username) / SSH ключ (если use_key=True)

    Args:
        device: Устройство для получения данных
        use_key: Использовать ли SSH ключ (False для диалогов где ключ не должен учитываться)
        key_path: Путь к закрытому ключу (по умолчанию - ключ по умолчанию). У хранилища
            ключей ядра ключ берётся из базы по имени (последняя часть пути).

    Returns:
        CredentialsResult с username, password и private_key
    """
    from core.services import ssh_keys

    core_store = ssh_keys.uses_core_store()
    if key_path is None:
        key_path = get_default_key_path()

    # Приоритет 0: учётные данные хоста
    login = None
    secret = None
    try:
        login, secret = resolve_credential(getattr(device, "credential_iid", None))
    except Exception:  # noqa: BLE001 - без учётных данных вход идёт как root без пароля
        logger.warning("Учётные данные хоста не прочитаны: %s", getattr(device, "credential_iid", None), exc_info=True)

    # Приоритет 0 -> 1: имя пользователя (учётные данные -> 'root')
    username = (login or "").strip() or "root"

    # Пароль - ТОЛЬКО из учётных данных (никаких override)
    password = secret or None

    # Приоритет 4: SSH ключ (только если use_key=True)
    private_key = None
    if use_key and core_store:
        private_key = _core_store_key(os.path.basename(key_path))
    elif use_key and os.path.exists(key_path):
        try:
            private_key = load_private_key(key_path)
            if private_key:
                logger.debug(
                    f"Загружен SSH ключ ({private_key.get_name()}): {key_path}"
                )
            else:
                logger.warning(f"Не удалось определить тип закрытого ключа {key_path}")
        except paramiko.PasswordRequiredException:
            logger.warning(f"Закрытый ключ {key_path} защищён паролем, пропускаем")
        except Exception as e:
            logger.error(f"Ошибка загрузки закрытого ключа {key_path}: {e}")

    return CredentialsResult(
        username=username, password=password, private_key=private_key
    )


def _core_store_key(name: str) -> Optional[paramiko.PKey]:
    """Ключ хранилища ключей ядра по имени (нет или не читается - None)."""
    from core.services import ssh_keys

    text = ssh_keys.private_key_text(name)
    if not text:
        return None
    try:
        return load_private_key_text(text)
    except paramiko.PasswordRequiredException:
        logger.warning(f"Ключ ядра {name} защищён паролем, пропускаем")
    except Exception as e:
        logger.error(f"Ошибка загрузки ключа ядра {name}: {e}")
    return None


def load_known_hosts(client: paramiko.SSHClient) -> None:
    """Загрузить known_hosts пользователя (каталог SSH ядра, в тестах DNO_SSH_DIR).

    load_system_host_keys() без аргумента читает только ~/.ssh/known_hosts и
    молча пропускает отсутствующий файл: так же и здесь.
    """
    path = os.path.join(str(ssh_dir()), "known_hosts")
    if os.path.exists(path):
        client.load_system_host_keys(path)


def key_lookup_options() -> dict[str, bool]:
    """Параметры поиска ключей paramiko.

    Paramiko сам перебирает агент и ~/.ssh/id_*. Если каталог SSH
    переопределён (DNO_SSH_DIR, тесты и снимки), настоящие ~/.ssh и агент
    пользователя не используются: ключи берутся только из этого каталога.
    """
    from core.services.ssh_keys import uses_core_store

    # Хранилище ключей ядра: агент и ~/.ssh учётной записи процесса (службы) не используются.
    if os.environ.get("DNO_SSH_DIR", "").strip() or uses_core_store():
        return {"look_for_keys": False, "allow_agent": False}
    return {}


def create_ssh_client(
    device: DeviceModel,
    *,
    client: paramiko.SSHClient | None = None,
    connect_timeout: float | None = None,
) -> paramiko.SSHClient:
    """Подключить SSH с общей политикой ключей и закрытием при любой ошибке."""
    client = client if client is not None else paramiko.SSHClient()
    try:
        if config.app.ssh.strict_host_checking:
            load_known_hosts(client)
            client.set_missing_host_key_policy(paramiko.RejectPolicy())
        else:
            client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
        creds = get_credentials(device)
        connect_timeout = config.app.ssh.connect_timeout if connect_timeout is None else connect_timeout
        client.connect(
            hostname=device.host,
            port=device.port or config.app.ssh.port or 22,
            username=creds.username,
            password=creds.password,
            pkey=creds.private_key,
            timeout=connect_timeout,
            banner_timeout=connect_timeout,
            auth_timeout=connect_timeout,
            channel_timeout=10,
            **key_lookup_options(),
        )
        return client
    except Exception:
        client.close()
        raise


class BaseCommandExecutor(ABC):
    """
    Базовый класс для всех исполнителей команд.

    Предоставляет:
    - Общую логику замены параметров
    - Методы для создания SSH клиента
    - Базовую обработку ошибок
    """

    def __init__(self, progress_callback: Optional[object] = None):
        """
        Инициализация исполнителя.

        Args:
            progress_callback: Объект для отправки прогресса (сигнал progress_update)
        """
        self._progress_callback = progress_callback
        self._abort_event = threading.Event()

    @property
    def aborting(self) -> bool:
        """Проверить, запрошено ли прерывание."""
        return self._abort_event.is_set()

    @aborting.setter
    def aborting(self, value: bool) -> None:
        """Установить или снять флаг прерывания."""
        if value:
            self._abort_event.set()
        else:
            self._abort_event.clear()

    def get_client(
        self, device: DeviceModel, timeout: int = DEFAULT_COMMAND_TIMEOUT
    ) -> paramiko.SSHClient:
        """Создать соединение с общей политикой SSH для команд и инструментов."""
        return create_ssh_client(device)

    def get_session(self, client: paramiko.SSHClient) -> paramiko.Channel:
        """
        Создание SSH сессии.

        Args:
            client: SSH клиент

        Returns:
            SSH сессия (Channel)
        """
        transport = client.get_transport()
        session = transport.open_session()
        session.get_pty()  # Запрос псевдо-терминала для интерактивного вывода
        return session

    def emit_progress(self, device: DeviceModel, message: str) -> None:
        """
        Отправка сообщения о прогрессе.

        Args:
            device: Устройство
            message: Сообщение
        """
        if self._progress_callback and hasattr(
            self._progress_callback, "progress_update"
        ):
            self._progress_callback.progress_update.emit(device, message)

    def emit_input_requested(self, device: DeviceModel) -> None:
        """
        Уведомление о запросе ввода от команды (детекция промпта в выводе).

        Пробрасывается через callback (CommandWorker) как сигнал input_requested,
        по образцу emit_progress.

        Args:
            device: Устройство, на котором команда ждёт ввод.
        """
        if self._progress_callback and hasattr(
            self._progress_callback, "input_requested"
        ):
            self._progress_callback.input_requested.emit(device)

    def emit_input_wait_changed(self, device: DeviceModel, waiting: bool) -> None:
        """Уведомить об изменении ожидания; старый сигнал сохранить для входа."""
        if self._progress_callback and hasattr(
            self._progress_callback, "input_wait_changed"
        ):
            self._progress_callback.input_wait_changed.emit(device, waiting)
        if waiting:
            self.emit_input_requested(device)

    @abstractmethod
    def execute(
        self,
        device: DeviceModel,
        command_text: str,
        timeout: int = DEFAULT_COMMAND_TIMEOUT,
    ) -> Tuple[str, bool]:
        """
        Выполнение команды.

        Args:
            device: Устройство для выполнения
            command_text: Текст команды
            timeout: Таймаут выполнения

        Returns:
            (вывод, успех)
        """
        pass

    def abort(self) -> None:
        """Запросить прерывание выполнения."""
        logger.info(f"{self.__class__.__name__}: Запрошено прерывание")
        self._abort_event.set()
