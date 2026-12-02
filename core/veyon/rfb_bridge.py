"""Рукопожатие Veyon Server (тип безопасности 40, вход по ключу) перед обычным RFB.

Сервер Veyon оборачивает VNC в прокси с собственным типом безопасности 40 и
проверкой подписи RSA. После рукопожатия соединение становится обычным RFB 3.8,
в который сервер вставляет свои сообщения типа 41 (`core/veyon/protocol.py`).

Порядок:
  1. Обмен версиями RFB 003.008 (по 12 байт).
  2. Сервер предлагает типы безопасности [40], клиент отвечает 40.
  3. Дальше сообщения VariantArrayMessage (`protocol.encode_message`).
  4. Сервер присылает список способов входа [Int n, Int тип...]; KeyFile = 3.
  5. Клиент отвечает [Int выбранный способ, QString пользователь]; имя пользователя
     сервер проверяет правилами доступа и показывает в окне подтверждения.
  6. Сервер присылает пустое подтверждение.
  7. Сервер присылает вызов [QByteArray 128 случайных байт].
  8. Клиент подписывает вызов RSA PKCS1v15-SHA512 и отправляет
     [QString имя ключа, QByteArray подпись].
  9. Результат проверки: 4 байта BE, 0 - успех.
 10. Контроль доступа: ClientInit (1 байт), затем ServerInit (может прийти через
     несколько секунд, пока работает окно подтверждения).
 11. ServerInit с нулевыми размерами - доступ запрещён, следом приходит причина
     (сообщение 41 функции контроля доступа, аргумент 0).
"""

from __future__ import annotations

import getpass
import logging
import socket
import struct
import threading

from core.veyon import protocol

log = logging.getLogger(__name__)

RFB_SEC_TYPE_VEYON = 40
RFB_VNC_AUTH_OK = 0
AUTH_TYPE_KEYFILE = protocol.AUTH_KEYFILE
CHALLENGE_SIZE = 128
MAX_SIGNATURE_SIZE = 8192
MAX_MESSAGE_SIZE = protocol.MAX_MESSAGE


class VeyonRFBError(Exception):
    """Ошибка протокола или соединения."""


class VeyonConnectError(VeyonRFBError):
    """Порт Veyon Server не принял соединение (хост выключен, порт закрыт)."""


class VeyonAuthError(VeyonRFBError):
    """Сервер не принял подпись."""


class VeyonAccessControlError(VeyonRFBError):
    """Доступ запрещён пользователем или правилами."""


def recv_exactly(sock: socket.socket, size: int) -> bytes:
    """Ровно size байт; закрытие соединения - VeyonRFBError."""
    buf = bytearray()
    while len(buf) < size:
        chunk = sock.recv(size - len(buf))
        if not chunk:
            raise VeyonRFBError(f"connection closed: expected {size} bytes, got {len(buf)}")
        buf.extend(chunk)
    return bytes(buf)


def recv_variant_message(sock: socket.socket, limit: int = protocol.MAX_MESSAGE) -> bytes:
    """Тело одного VariantArrayMessage (без длины)."""
    size = struct.unpack(">I", recv_exactly(sock, 4))[0]
    if size > limit:
        raise VeyonRFBError(f"message too large: {size} bytes")
    return recv_exactly(sock, size)


def _read_values(payload: bytes) -> list:
    try:
        return protocol.decode_message(payload)
    except protocol.VeyonProtocolError as error:
        raise VeyonRFBError(f"invalid Veyon message: {error}") from None


def _sign_challenge(private_key, challenge: bytes) -> bytes:
    """RSASSA-PKCS1-v1_5 с SHA-512 (EMSA3_SHA512 в QCA)."""
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import padding

    return private_key.sign(challenge, padding.PKCS1v15(), hashes.SHA512())


def _load_private_key(key_data: str):
    from cryptography.hazmat.primitives.serialization import load_pem_private_key

    return load_pem_private_key(key_data.encode("utf-8"), password=None)


# Сообщения клиента, которые пропускает прокси Veyon Server; любое другое закрывает соединение.
RFB_MSG_SET_PIXEL_FORMAT = 0
RFB_MSG_SET_ENCODINGS = 2
RFB_MSG_FRAMEBUFFER_UPDATE_REQUEST = 3
RFB_MSG_KEY_EVENT = 4
RFB_MSG_POINTER_EVENT = 5
_PROXY_ALLOWED = {RFB_MSG_SET_PIXEL_FORMAT, RFB_MSG_SET_ENCODINGS, RFB_MSG_FRAMEBUFFER_UPDATE_REQUEST,
                  RFB_MSG_KEY_EVENT, RFB_MSG_POINTER_EVENT}
_INPUT = {RFB_MSG_KEY_EVENT, RFB_MSG_POINTER_EVENT}
# Кодировки, которые разбирает прокси Veyon Server (VncClientProtocol::handleRect): прямоугольник
# другой кодировки закрывает соединение. Extended Clipboard (0xC0A1E5CE) особенно опасен: сервер
# отвечает сообщением буфера обмена с отрицательной длиной, прокси читает её как беззнаковую,
# навсегда ждёт данных и подвешивает весь Veyon Server хоста (проверено на МОС, Veyon 4.x).
_PROXY_ENCODINGS = frozenset({
    0, 1, 2, 4, 5, 6, 7, 9, 10, 16, 17,  # Raw, CopyRect, RRE, CoRRE, Hextile, Zlib, Tight, Ultra, UltraZip, ZRLE, ZYWRLE
    -223, -224, -232, -239, -240, -308,  # DesktopSize, LastRect, PointerPos, RichCursor, XCursor, ExtendedDesktopSize
    -131072, -131071, -131070, -131069,  # KeyboardLedState, SupportedMessages, SupportedEncodings, ServerIdentity
})


def _proxy_encoding(value: int) -> bool:
    """Кодировка, безопасная для прокси Veyon: уровни сжатия и качества прямоугольников не дают."""
    return value in _PROXY_ENCODINGS or -256 <= value <= -247 or -32 <= value <= -23


def proxy_set_encodings(message: bytes) -> bytes:
    """SetEncodings только с кодировками, которые выдерживает прокси Veyon (пустой список - Raw)."""
    count = struct.unpack_from(">H", message, 2)[0]
    values = [value for value in struct.unpack_from(f">{count}i", message, 4) if _proxy_encoding(value)] or [0]
    return struct.pack(f">BBH{len(values)}i", RFB_MSG_SET_ENCODINGS, 0, len(values), *values)
_MAX_CLIENT_MESSAGE = 16 * 1024 * 1024


def _client_message_size(data: bytes | bytearray) -> int | None:
    """Длина сообщения клиента RFB в начале data; None - данных ещё мало.

    Кроме разрешённых прокси, известны сообщения, которые клиенты отправляют сами
    (буфер обмена, уменьшение кадра kmsvnc, SetDesktopSize, Fence, непрерывные
    обновления, расширенные клавиши QEMU): их фильтр отбрасывает, не ломая поток.
    """
    kind = data[0]
    fixed = {0: 20, 3: 10, 4: 8, 5: 6, 150: 10, 255: 12, 0xC4: 6}.get(kind)
    if fixed is not None:
        return fixed
    if kind == 2:
        return None if len(data) < 4 else 4 + 4 * struct.unpack_from(">H", data, 2)[0]
    if kind == 6:
        return None if len(data) < 8 else 8 + abs(struct.unpack_from(">i", data, 4)[0])
    if kind == 248:
        return None if len(data) < 9 else 9 + data[8]
    if kind == 251:
        return None if len(data) < 8 else 8 + 16 * data[6]
    raise VeyonRFBError(f"unsupported RFB client message type {kind}")


class RfbClientFilter:
    """Поток клиент -> сервер через прокси Veyon: только разрешённые сообщения.

    Сообщения могут приходить частями и пачками (WebSocket не обязан совпадать с
    границами сообщений RFB). `view_only` отбрасывает ввод (клавиатура и мышь), из
    SetEncodings убираются кодировки, которых прокси не знает (`proxy_set_encodings`).
    """

    def __init__(self, view_only: bool = False) -> None:
        self.view_only = view_only
        self._buffer = bytearray()

    def feed(self, data: bytes) -> bytes:
        """Принять данные клиента; вернуть то, что можно отправить серверу."""
        self._buffer.extend(data)
        out = bytearray()
        while self._buffer:
            size = _client_message_size(self._buffer)
            if size is None or len(self._buffer) < size:
                if size is not None and size > _MAX_CLIENT_MESSAGE:
                    raise VeyonRFBError("RFB client message too large")
                break
            kind = self._buffer[0]
            if kind == RFB_MSG_SET_ENCODINGS:
                out.extend(proxy_set_encodings(bytes(self._buffer[:size])))
            elif kind in _PROXY_ALLOWED and not (self.view_only and kind in _INPUT):
                out.extend(self._buffer[:size])
            del self._buffer[:size]
        return bytes(out)


class VeyonRFBHandshake:
    """Рукопожатие Veyon по TCP; после успеха сокет в состоянии обычного RFB."""

    def __init__(
        self,
        host: str,
        port: int = 11100,
        key_data: str = "",
        key_name: str = "teacher",
        username: str = "",
        connect_timeout: float = 10.0,
        access_control_timeout: float = 60.0,
    ) -> None:
        self.host = host
        self.port = port
        self.key_data = key_data
        self.key_name = key_name
        self.username = username or getpass.getuser()
        self.connect_timeout = connect_timeout
        self.access_control_timeout = access_control_timeout
        self._sock: socket.socket | None = None
        self._cancelled = threading.Event()

    def cancel(self) -> None:
        """Прервать рукопожатие из другого потока (окно ушло, ядро завершается)."""
        self._cancelled.set()
        sock = self._sock
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

    def connect(self) -> tuple[socket.socket, bytes]:
        """Подключение и рукопожатие: (сокет, сырой ServerInit для клиента RFB)."""
        if self._cancelled.is_set():
            raise VeyonRFBError("Подключение отменено")
        try:
            self._sock = socket.create_connection((self.host, self.port), timeout=self.connect_timeout)
            # Отмена могла прийти, пока connect ещё не передал сокет владельцу.
            if self._cancelled.is_set():
                self._close_quietly()
                raise VeyonRFBError("Подключение отменено")
            self._sock.settimeout(self.connect_timeout)
            self._sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except VeyonRFBError:
            raise
        except Exception as error:
            raise VeyonConnectError(f"cannot connect to {self.host}:{self.port}: {error}") from None
        try:
            self._do_rfb_version_exchange()
            self._do_security_type_negotiation()
            self._do_auth_type_negotiation()
            signature = self._sign(self._receive_challenge())
            self._sock.sendall(protocol.encode_message(self.key_name, signature))
            self._check_security_result()
            width, height, name, raw = self._wait_for_server_init()
            log.info("VeyonRFB: рукопожатие с %s выполнено (%r, %sx%s)", self.host, name, width, height)
            self._sock.settimeout(None)
            return self._sock, raw
        except VeyonRFBError:
            self._close_quietly()
            raise
        except Exception as error:
            self._close_quietly()
            raise VeyonRFBError(f"handshake failed for {self.host}: {error}") from None

    def _do_rfb_version_exchange(self) -> None:
        version = recv_exactly(self._sock, 12)
        if not version.startswith(b"RFB "):
            raise VeyonRFBError(f"invalid RFB version: {version!r}")
        self._sock.sendall(b"RFB 003.008\n")

    def _do_security_type_negotiation(self) -> None:
        count = recv_exactly(self._sock, 1)[0]
        if count == 0:
            # RFB 3.8: отказ с причиной (u32 длина и текст).
            size = struct.unpack(">I", recv_exactly(self._sock, 4))[0]
            reason = recv_exactly(self._sock, min(size, 4096)).decode("utf-8", errors="replace")
            raise VeyonRFBError(f"server refused connection: {reason}")
        types = recv_exactly(self._sock, count)
        if RFB_SEC_TYPE_VEYON not in types:
            raise VeyonRFBError(f"Veyon security type {RFB_SEC_TYPE_VEYON} not offered: {list(types)}")
        self._sock.sendall(bytes([RFB_SEC_TYPE_VEYON]))

    def _do_auth_type_negotiation(self) -> None:
        values = _read_values(recv_variant_message(self._sock, protocol.MAX_AUTH_MESSAGE))
        count = values[0] if values else None
        if not isinstance(count, int) or count < 1 or len(values) < count + 1:
            raise VeyonRFBError(f"invalid auth type count: {count}")
        auth_types = values[1:count + 1]
        if AUTH_TYPE_KEYFILE not in auth_types:
            raise VeyonAuthError(f"KeyFile auth (type {AUTH_TYPE_KEYFILE}) not offered: {auth_types}")
        self._sock.sendall(protocol.encode_message(AUTH_TYPE_KEYFILE, self.username))
        recv_variant_message(self._sock, protocol.MAX_AUTH_MESSAGE)

    def _receive_challenge(self) -> bytes:
        values = _read_values(recv_variant_message(self._sock, protocol.MAX_AUTH_MESSAGE))
        challenge = values[0] if values else None
        if not isinstance(challenge, (bytes, bytearray)):
            raise VeyonRFBError("challenge is not a QByteArray")
        if len(challenge) != CHALLENGE_SIZE:
            raise VeyonRFBError(f"challenge size mismatch: expected {CHALLENGE_SIZE}, got {len(challenge)}")
        return bytes(challenge)

    def _sign(self, challenge: bytes) -> bytes:
        try:
            private_key = _load_private_key(self.key_data)
        except Exception as error:
            raise VeyonRFBError(f"cannot load private key: {error}") from None
        try:
            signature = _sign_challenge(private_key, challenge)
        except Exception as error:
            raise VeyonRFBError(f"cannot sign challenge: {error}") from None
        if len(signature) > MAX_SIGNATURE_SIZE:
            raise VeyonRFBError(f"signature too large: {len(signature)} bytes")
        return signature

    def _check_security_result(self) -> None:
        try:
            result = struct.unpack(">I", recv_exactly(self._sock, 4))[0]
        except VeyonRFBError:
            # Сервер при неверной подписи закрывает соединение без кода результата.
            raise VeyonAuthError("authentication failed: connection closed") from None
        if result != RFB_VNC_AUTH_OK:
            raise VeyonAuthError(f"authentication failed: result code {result}")

    def _wait_for_server_init(self) -> tuple[int, int, str, bytes]:
        """ClientInit и ожидание ServerInit (контроль доступа может занять время)."""
        self._sock.sendall(b"\x01")
        self._sock.settimeout(self.access_control_timeout)
        try:
            header = recv_exactly(self._sock, 24)
        except socket.timeout:
            raise VeyonAccessControlError(
                f"access control timed out after {self.access_control_timeout}s") from None
        except VeyonRFBError:
            raise VeyonAccessControlError("access denied: connection closed") from None
        width, height = struct.unpack_from(">HH", header, 0)
        name_len = struct.unpack_from(">I", header, 20)[0]
        if name_len > protocol.MAX_AUTH_MESSAGE:
            raise VeyonRFBError(f"desktop name too long: {name_len}")
        name_bytes = recv_exactly(self._sock, name_len) if name_len > 0 else b""
        if width == 0 and height == 0:
            # Причину сервер присылает сообщением функции контроля доступа (тип 41).
            reason = "access denied"
            try:
                self._sock.settimeout(min(self.connect_timeout, 5.0))
                if recv_exactly(self._sock, 1)[0] == protocol.FEATURE_MESSAGE_TYPE:
                    message = protocol.FeatureMessage.decode(
                        recv_variant_message(self._sock, protocol.MAX_AUTH_MESSAGE))
                    detail = message.argument(0)
                    if isinstance(detail, str) and detail:
                        reason = detail
            except Exception:  # noqa: BLE001 - причина необязательна
                pass
            raise VeyonAccessControlError(reason)
        return width, height, name_bytes.decode("latin-1", errors="replace"), header + name_bytes

    def _close_quietly(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except Exception:  # noqa: BLE001
                pass
            self._sock = None
