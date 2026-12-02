"""Родной протокол Veyon Server: значения QVariant, VariantArrayMessage и FeatureMessage.

Veyon Server хоста (порт `veyon.server_port` + номер сеанса) говорит на RFB с собственным
типом безопасности 40 и собственным типом сообщения 41 в обе стороны. Служебные данные
идут сообщениями VariantArrayMessage: длина (u32 BE) и значения QVariant в QDataStream
версии Qt_5_5: [u32 тип][u8 null][тело]. Сервер принимает только типы из `TYPES` и
проверяет пределы размеров (строка до 64 КиБ байтов, массив до 16 МиБ, контейнер до 1024
элементов, вложенность до 3), поэтому кодировщик держится тех же пределов.

FeatureMessage: байт 41, затем VariantArrayMessage из трёх значений: QUuid функции, qint32
команда, QVariantMap аргументов с ключами "0", "1", ... (номер аргумента функции строкой).
Сервер сам присылает сведения (пользователь, сеанс, активные функции, мониторы) после
обновлений кадра, если они изменились; время сеанса меняется каждую секунду.
"""

from __future__ import annotations

import struct
import uuid
from dataclasses import dataclass, field
from typing import Any, Callable

# Типы QVariant в QDataStream Qt_5_5 (номера QMetaType Qt 5).
T_BOOL = 1
T_INT = 2
T_LONGLONG = 4
T_MAP = 8
T_LIST = 9
T_STRING = 10
T_STRINGLIST = 11
T_BYTEARRAY = 12
T_RECT = 19
T_UUID = 30
TYPES = frozenset({T_BOOL, T_INT, T_LONGLONG, T_MAP, T_LIST, T_STRING, T_STRINGLIST, T_BYTEARRAY, T_RECT, T_UUID})

MAX_STRING_BYTES = 64 * 1024
MAX_BYTEARRAY = 16 * 1024 * 1024
MAX_CONTAINER = 1024
MAX_DEPTH = 3
MAX_MESSAGE = 32 * 1024 * 1024
MAX_AUTH_MESSAGE = 64 * 1024
_NULL = 0xFFFFFFFF

FEATURE_MESSAGE_TYPE = 41

# Способы входа (RfbVeyonAuth::Type).
AUTH_KEYFILE = 3
AUTH_LOGON = 4
AUTH_TOKEN = 5


class VeyonProtocolError(ValueError):
    """Неверные или слишком большие данные протокола Veyon."""


class StringList(list):
    """Список строк, который передаётся как QStringList (обычный list - QVariantList)."""


@dataclass(frozen=True)
class Rect:
    """QRect: левый верхний угол и размер (в потоке - левая, верхняя, правая, нижняя)."""

    x: int
    y: int
    width: int
    height: int


# --- Кодирование ---------------------------------------------------------------------------


def _string_body(text: str) -> bytes:
    data = text.encode("utf-16-be")
    if len(data) > MAX_STRING_BYTES:
        raise VeyonProtocolError("Строка длиннее 64 КиБ")
    return struct.pack(">I", len(data)) + data


def _check_container(size: int) -> None:
    if size > MAX_CONTAINER:
        raise VeyonProtocolError("Больше 1024 элементов в контейнере")


def encode_variant(value: Any, depth: int = 0) -> bytes:
    """Одно значение QVariant; тип выбирается по типу Python."""
    if depth > MAX_DEPTH:
        raise VeyonProtocolError("Слишком глубокая вложенность")
    if isinstance(value, bool):
        return struct.pack(">IBB", T_BOOL, 0, int(value))
    if isinstance(value, int):
        if -(2**31) <= value < 2**31:
            return struct.pack(">IBi", T_INT, 0, value)
        return struct.pack(">IBq", T_LONGLONG, 0, value)
    if isinstance(value, str):
        return struct.pack(">IB", T_STRING, 0) + _string_body(value)
    if isinstance(value, (bytes, bytearray)):
        if len(value) > MAX_BYTEARRAY:
            raise VeyonProtocolError("Массив больше 16 МиБ")
        return struct.pack(">IBI", T_BYTEARRAY, 0, len(value)) + bytes(value)
    if isinstance(value, uuid.UUID):
        return struct.pack(">IB", T_UUID, 0) + value.bytes
    if isinstance(value, Rect):
        return struct.pack(">IBiiii", T_RECT, 0, value.x, value.y, value.x + value.width - 1,
                           value.y + value.height - 1)
    if isinstance(value, StringList):
        _check_container(len(value))
        return struct.pack(">IBI", T_STRINGLIST, 0, len(value)) + b"".join(_string_body(str(item)) for item in value)
    if isinstance(value, (list, tuple)):
        _check_container(len(value))
        return struct.pack(">IBI", T_LIST, 0, len(value)) + b"".join(
            encode_variant(item, depth + 1) for item in value)
    if isinstance(value, dict):
        _check_container(len(value))
        parts = [struct.pack(">IBI", T_MAP, 0, len(value))]
        for key, item in value.items():
            parts.append(_string_body(str(key)))
            parts.append(encode_variant(item, depth + 1))
        return b"".join(parts)
    raise VeyonProtocolError(f"Тип {type(value).__name__} не передаётся Veyon")


def encode_message(*values: Any) -> bytes:
    """VariantArrayMessage: длина и значения подряд."""
    payload = b"".join(encode_variant(value) for value in values)
    if len(payload) > MAX_MESSAGE:
        raise VeyonProtocolError("Сообщение больше 32 МиБ")
    return struct.pack(">I", len(payload)) + payload


# --- Разбор --------------------------------------------------------------------------------


class VariantReader:
    """Чтение значений QVariant из тела VariantArrayMessage с пределами сервера Veyon."""

    def __init__(self, payload: bytes) -> None:
        self._data = memoryview(payload)
        self._pos = 0

    @property
    def at_end(self) -> bool:
        return self._pos >= len(self._data)

    def _take(self, size: int) -> memoryview:
        if size < 0 or self._pos + size > len(self._data):
            raise VeyonProtocolError("Сообщение Veyon обрезано")
        chunk = self._data[self._pos:self._pos + size]
        self._pos += size
        return chunk

    def _u32(self) -> int:
        return struct.unpack(">I", self._take(4))[0]

    def _string(self) -> str:
        size = self._u32()
        if size == _NULL:
            return ""
        if size > MAX_STRING_BYTES or size % 2:
            raise VeyonProtocolError("Неверная длина строки")
        return bytes(self._take(size)).decode("utf-16-be", errors="replace")

    def _count(self) -> int:
        count = self._u32()
        if count > MAX_CONTAINER:
            raise VeyonProtocolError("Слишком много элементов")
        return count

    def read(self, depth: int = 0) -> Any:
        """Следующее значение (null-значение - None для строк и массивов не возвращается)."""
        if depth > MAX_DEPTH:
            raise VeyonProtocolError("Слишком глубокая вложенность")
        kind = self._u32()
        self._take(1)  # признак null: тело всё равно записано
        if kind == T_BOOL:
            return bool(self._take(1)[0])
        if kind == T_INT:
            return struct.unpack(">i", self._take(4))[0]
        if kind == T_LONGLONG:
            return struct.unpack(">q", self._take(8))[0]
        if kind == T_STRING:
            return self._string()
        if kind == T_BYTEARRAY:
            size = self._u32()
            if size == _NULL:
                return b""
            if size > MAX_BYTEARRAY:
                raise VeyonProtocolError("Массив больше 16 МиБ")
            return bytes(self._take(size))
        if kind == T_UUID:
            return uuid.UUID(bytes=bytes(self._take(16)))
        if kind == T_RECT:
            left, top, right, bottom = struct.unpack(">iiii", self._take(16))
            return Rect(left, top, right - left + 1, bottom - top + 1)
        if kind == T_STRINGLIST:
            return StringList(self._string() for _ in range(self._count()))
        if kind == T_LIST:
            return [self.read(depth + 1) for _ in range(self._count())]
        if kind == T_MAP:
            result: dict[str, Any] = {}
            for _ in range(self._count()):
                key = self._string()
                result[key] = self.read(depth + 1)
            return result
        raise VeyonProtocolError(f"Тип QVariant {kind} не поддерживается")


def decode_message(payload: bytes) -> list[Any]:
    """Все значения тела VariantArrayMessage."""
    reader = VariantReader(payload)
    values = []
    while not reader.at_end:
        values.append(reader.read())
    return values


# --- FeatureMessage ------------------------------------------------------------------------


@dataclass(frozen=True)
class FeatureMessage:
    uid: uuid.UUID
    command: int = 0
    arguments: dict[str, Any] = field(default_factory=dict)

    def encode(self) -> bytes:
        """Сообщение RFB клиента: тип 41 и VariantArrayMessage."""
        return bytes((FEATURE_MESSAGE_TYPE,)) + encode_message(self.uid, int(self.command), dict(self.arguments))

    @classmethod
    def decode(cls, payload: bytes) -> "FeatureMessage":
        """Тело VariantArrayMessage после типа 41 и длины."""
        reader = VariantReader(payload)
        uid = reader.read()
        command = reader.read()
        arguments = reader.read() if not reader.at_end else {}
        if not isinstance(uid, uuid.UUID) or not isinstance(command, int) or not isinstance(arguments, dict):
            raise VeyonProtocolError("Неверное сообщение функции Veyon")
        return cls(uid, command, arguments)

    def argument(self, index: int, default: Any = None) -> Any:
        return self.arguments.get(str(index), default)


def _uid(text: str) -> uuid.UUID:
    return uuid.UUID(text)


# Функции Veyon (uid из плагинов Veyon).
SCREEN_LOCK = _uid("ccb535a2-1d24-4cc1-a709-8b47d2b2ac79")
LOCK_INPUT_DEVICES = _uid("e4a77879-e544-4fec-bc18-e534f33b934c")
USER_LOGOFF = _uid("7311d43d-ab53-439e-a03a-8cb25f7ed526")
USER_LOGIN = _uid("7310707d-3918-460d-a949-65bd152cb958")
POWER_DOWN = _uid("6f5a27a0-0e2f-496e-afcc-7aae62eede10")
REBOOT = _uid("4f7d98f0-395a-4fff-b968-e49b8d0f748c")
START_APP = _uid("da9ca56a-b2ad-4fff-8f8a-929b2927b442")
OPEN_WEBSITE = _uid("8a11a75d-b3db-48b6-b9cb-f8422ddd5b0c")
TEXT_MESSAGE = _uid("e75ae9c8-ac17-4d00-8f0d-019348346208")
# Встроенные функции режима наблюдения (MonitoringMode).
MONITORING_MODE = _uid("edad8259-b4ef-4ca5-90e6-f238d0fda694")
QUERY_APPLICATION_VERSION = _uid("58f5d5d5-9929-48f4-a995-f221c150ae26")
QUERY_ACTIVE_FEATURES = _uid("a0a96fba-425d-414a-aaf4-352b76d7c4f3")
USER_INFO = _uid("79a5e74d-50bd-4aab-8012-0e70dc08cc72")
SESSION_INFO = _uid("699ed9dd-f58b-477b-a0af-df8105571b3c")
QUERY_SCREENS = _uid("d5bbc486-7bc5-4c36-a9a8-1566c8b0091a")

# Команды.
COMMAND_DEFAULT = 0
LOCK_START = 0
LOCK_STOP = 1
MONITORING_PING = 0
MONITORING_MIN_UPDATE_INTERVAL = 1


def ping() -> FeatureMessage:
    """Ping режима наблюдения: сервер возвращает то же сообщение после всех прежних."""
    return FeatureMessage(MONITORING_MODE, MONITORING_PING)


def minimum_update_interval(milliseconds: int) -> FeatureMessage:
    """Не чаще одного обновления кадра за интервал (0 - без ограничения)."""
    return FeatureMessage(MONITORING_MODE, MONITORING_MIN_UPDATE_INTERVAL, {"4": int(milliseconds)})


def is_ping_reply(message: FeatureMessage) -> bool:
    return message.uid == MONITORING_MODE and message.command == MONITORING_PING


# Открытая часть ключа, который вшит в каждую сборку Veyon (core/resources/default-pkey.pem):
# им функция входа шифрует пароль, сервер расшифровывает своей копией закрытой части.
# Это не защита (ключ общий для всех установок), а формат, который ждёт сервер.
DEFAULT_LOGIN_PUBLIC_KEY = """-----BEGIN PUBLIC KEY-----
MIICIjANBgkqhkiG9w0BAQEFAAOCAg8AMIICCgKCAgEAw4Hdng+S29WpUrVHGnVu
gAZkPpKYBGcDH1kaOSBsLoMfz+Q8RSbYNrQifqVT/AkOAqeu/F0z3cbDvG5Tfzh8
rphMQTaDsOVgzao4QpzlVhKst7xQAix9YTN1h9iDTvyJqPFkV8OfjB6RvpkNs5XG
Cp/ZGo56fzvNPSfROhRW4Ufb+2BSB/jeLxT2p+ojFsymY/nGUjULdLBNeCzvbDU0
0W9crquSgrdL6fADbV2jhvs8gNUCmN+y8L7PSGPtqCfUA95vCoNh8nYWxi/FdebC
+WNGGqACAqa/USv4SsF4GMvd8T+o+kP6XPF9mKftl75Sg6Lelf4VbiRFSSnjTIQF
gIE3T0jpPhB221CkIBbVrS42bGXZaLVvhT2UCi4QCH2g/KuT3xS7O6eUPEmc9sIS
j+H5WtQzh8I4KGP20yj5NpeUOBg3tURfaPMCh/9GIBYAI31H3cf5gTqpAo95HiEQ
vbKxm6S5btNesOHkfRpulvDcePHtYp/Ht4CyHWJwAqLcbZ/H/Vu3cBVcuA6j5+sh
38hftS2WjdRhz8h93H+Ire41hSEpNiObthn7wjXHzImiZw9Mletc/RvBRMh4WRA3
srnZieAlyke2n9gQep0HHE6dO3UzQz1sNJcbzywg3ymFGjexaVGUDH4LrANhrEbb
sQxXUxcWPWJQWj1N9H9nCwkCAwEAAQ==
-----END PUBLIC KEY-----
"""


def encrypt_login_password(password: str) -> str:
    """Пароль функции входа: RSA-OAEP (SHA-1, как у QCA) общим ключом Veyon, в hex."""
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import padding
    from cryptography.hazmat.primitives.serialization import load_pem_public_key

    key = load_pem_public_key(DEFAULT_LOGIN_PUBLIC_KEY.encode("ascii"))
    encrypted = key.encrypt(password.encode("utf-8"),
                            padding.OAEP(mgf=padding.MGF1(algorithm=hashes.SHA1()), algorithm=hashes.SHA1(), label=None))
    return encrypted.hex()


def _as_list(value: Any) -> StringList:
    if isinstance(value, str):
        return StringList([value])
    return StringList(str(item) for item in value or [])


# Функции службы: метод -> построитель сообщения по аргументам метода.
FEATURE_MESSAGES: dict[str, Callable[[tuple], FeatureMessage]] = {
    "lock_screen": lambda args: FeatureMessage(SCREEN_LOCK, LOCK_START),
    "unlock_screen": lambda args: FeatureMessage(SCREEN_LOCK, LOCK_STOP),
    "lock_input_devices": lambda args: FeatureMessage(LOCK_INPUT_DEVICES, LOCK_START),
    "unlock_input_devices": lambda args: FeatureMessage(LOCK_INPUT_DEVICES, LOCK_STOP),
    "logoff_user": lambda args: FeatureMessage(USER_LOGOFF),
    "login_user": lambda args: FeatureMessage(USER_LOGIN, COMMAND_DEFAULT, {
        "0": str(args[0]), "1": encrypt_login_password(str(args[1]))}),
    "start_app": lambda args: FeatureMessage(START_APP, COMMAND_DEFAULT, {"0": _as_list(args[0])}),
    "open_website": lambda args: FeatureMessage(OPEN_WEBSITE, COMMAND_DEFAULT, {"1": _as_list(args[0])}),
    "text_message": lambda args: FeatureMessage(TEXT_MESSAGE, COMMAND_DEFAULT, {
        "0": str(args[0]), "1": int(args[1]) if len(args) > 1 else 1, "2": str(args[2]) if len(args) > 2 else ""}),
    "power_down": lambda args: FeatureMessage(POWER_DOWN),
    "reboot": lambda args: FeatureMessage(REBOOT),
}
