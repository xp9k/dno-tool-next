"""Поиск потока RTSP камеры по известным путям производителей.

Каждый путь проверяется запросом DESCRIBE (RFC 2326) со входом Basic или Digest: ответ 200
с видео в описании SDP - поток найден, 404 и подобные - путь не подходит. Кадр не
декодируется: путь - один короткий обмен по TCP, перебор всего списка занимает секунды.

Отказ во входе останавливает перебор камеры сразу: камеры многих производителей
блокируют учётную запись после нескольких неудачных входов подряд.

Потоки HTTP и RTMP и поиск всех видов потоков хоста (сканер) - core/cameras/streams.py.
"""

from __future__ import annotations

import hashlib
import ipaddress
import os
import re
import socket
import ssl
from base64 import b64encode
from dataclasses import dataclass
from typing import Callable

from core.cameras.model import RTSP_PORT, STREAM_PORTS, parse_camera_endpoint

# Запасной порт: часть камер и программных серверов RTSP слушает его вместо 554.
ALT_RTSP_PORT = 8554
_MAX_REPLY = 64 * 1024

# Итоги поиска (поле status события `cameras.discover`).
FOUND = "found"
UNCHANGED = "unchanged"
AUTH = "auth"
CREDENTIALS = "credentials"
UNREACHABLE = "unreachable"
NOT_FOUND = "not_found"
ERROR = "error"
CANCELLED = "cancelled"


@dataclass(frozen=True)
class StreamPath:
    vendor: str
    path: str
    # Слова заголовка Server ответа камеры: путь своего производителя пробуется раньше остальных.
    hints: tuple[str, ...] = ()


# Основные потоки известных камер, самые распространённые - первыми.
KNOWN_PATHS: tuple[StreamPath, ...] = (
    StreamPath("Dahua", "/cam/realmonitor?channel=1&subtype=0", ("dahua", "amcrest", "imou", "lorex")),
    StreamPath("Hikvision", "/Streaming/Channels/101", ("hikvision", "hiwatch", "ezviz", "hik")),
    StreamPath("Hikvision", "/h264/ch1/main/av_stream", ("hikvision", "hiwatch", "hik")),
    StreamPath("Uniview", "/unicast/c1/s0/live", ("uniview", "unv")),
    StreamPath("Uniview", "/media/video1", ("uniview", "unv", "sony")),
    StreamPath("Trassir", "/live/main", ("trassir",)),
    StreamPath("Axis", "/axis-media/media.amp", ("axis",)),
    StreamPath("Hanwha", "/profile2/media.smp", ("hanwha", "samsung", "wisenet")),
    StreamPath("Hanwha", "/profile1/media.smp", ("hanwha", "samsung", "wisenet")),
    StreamPath("Reolink", "/h264Preview_01_main", ("reolink",)),
    StreamPath("Reolink", "/Preview_01_main", ("reolink",)),
    StreamPath("TP-Link", "/stream1", ("tp-link", "tapo", "vigi")),
    StreamPath("Milesight", "/main", ("milesight",)),
    StreamPath("Vivotek", "/live.sdp", ("vivotek",)),
    StreamPath("D-Link", "/live1.sdp", ("d-link", "dlink")),
    StreamPath("Foscam", "/videoMain", ("foscam",)),
    StreamPath("Panasonic", "/MediaInput/h264", ("panasonic",)),
    StreamPath("Beward", "/h264", ("beward",)),
    StreamPath("Xiongmai", "/11", ("h264dvr", "xiongmai", "hisilicon", "hipcam", "xm")),
    StreamPath("ONVIF", "/onvif1", ()),
    StreamPath("ONVIF", "/onvif/profile1", ()),
    StreamPath("ONVIF", "/live/ch00_0", ()),
    StreamPath("", "/live", ()),
    StreamPath("", "/", ()),
)


@dataclass
class DiscoveryResult:
    status: str
    # Адрес для поля окна (как его вводит человек); пусто - поток не найден.
    address: str = ""
    vendor: str = ""
    message: str = ""
    tried: int = 0
    # Вид потока: RTSP, MJPEG, HLS, HTTP, RTMP.
    kind: str = "RTSP"


# Поиск по подсети не отдаёт пароль открытым текстом неизвестному хосту.
PLAIN_LOGIN_REFUSED = (
    "Камера принимает пароль только открытым текстом (Basic), при поиске по сети он не отправляется. "
    "Добавьте камеру и нажмите «Найти потоки».")


class RtspError(Exception):
    """Ответ не по протоколу RTSP."""


@dataclass
class _Reply:
    status: int
    server: str
    challenges: list[str]
    body: str


def _matches(server: str, hints: tuple[str, ...]) -> bool:
    """Короткие слова сравниваются целиком, длинные - как часть заголовка."""
    words = set(re.split(r"[^a-z0-9-]+", server))
    return any(hint in words if len(hint) < 4 else hint in server for hint in hints)


def vendor_of(path: str) -> str:
    for known in KNOWN_PATHS:
        if known.vendor and known.path == path:
            return known.vendor
    return ""


def _explicit_port(address: str) -> bool:
    """Задан ли порт в адресе явно (иначе пробуется и запасной порт)."""
    rest = re.sub(r"^[a-zA-Z][a-zA-Z0-9+.-]*://", "", address.strip())
    authority = re.split(r"[/?#]", rest, maxsplit=1)[0]
    authority = re.sub(r"^\[[^\]]*\]", "", authority)
    return re.search(r":\d+$", authority) is not None


def display_address(scheme: str, host: str, port: int, path: str) -> str:
    """Адрес для колонки «Адрес потока»: без схемы rtsp:// и без порта схемы по умолчанию."""
    authority = f"[{host}]" if ":" in host else host
    prefix = "" if scheme == "rtsp" else f"{scheme}://"
    return f"{prefix}{authority}{'' if port == STREAM_PORTS[scheme] else f':{port}'}{path}"


def _challenge(value: str) -> tuple[str, dict[str, str]]:
    scheme, _, rest = value.strip().partition(" ")
    params = {m.group(1).lower(): m.group(2) if m.group(2) is not None else m.group(3)
              for m in re.finditer(r'(\w+)\s*=\s*(?:"((?:[^"\\]|\\.)*)"|([^,\s]*))', rest)}
    return scheme.lower(), params


def _pick(challenges: list[str]) -> tuple[str, dict[str, str]] | None:
    """Digest лучше Basic: пароль не уходит открытым."""
    parsed = [_challenge(value) for value in challenges]
    for scheme in ("digest", "basic"):
        for item in parsed:
            if item[0] == scheme:
                return item
    return None


def _quote(value: str) -> str:
    return value.replace("\\", "\\\\").replace('"', '\\"')


def authorization(challenge: tuple[str, dict[str, str]], login: str, password: str, uri: str,
                  method: str = "DESCRIBE") -> str:
    """Заголовок Authorization по вызову камеры (Basic или Digest MD5/SHA-256, qop=auth)."""
    scheme, params = challenge
    if scheme == "basic":
        return "Basic " + b64encode(f"{login}:{password}".encode()).decode()
    algorithm = params.get("algorithm", "MD5")
    digest = hashlib.sha256 if algorithm.upper().startswith("SHA-256") else hashlib.md5

    def h(text: str) -> str:
        return digest(text.encode()).hexdigest()

    realm, nonce = params.get("realm", ""), params.get("nonce", "")
    cnonce = os.urandom(8).hex()
    ha1 = h(f"{login}:{realm}:{password}")
    if algorithm.upper().endswith("-SESS"):
        ha1 = h(f"{ha1}:{nonce}:{cnonce}")
    ha2 = h(f"{method}:{uri}")
    qops = [item.strip() for item in params.get("qop", "").split(",") if item.strip()]
    parts = [f'username="{_quote(login)}"', f'realm="{_quote(realm)}"', f'nonce="{_quote(nonce)}"', f'uri="{uri}"']
    if "auth" in qops:
        response = h(f"{ha1}:{nonce}:00000001:{cnonce}:auth:{ha2}")
        parts += [f'response="{response}"', "qop=auth", "nc=00000001", f'cnonce="{cnonce}"']
    else:
        parts.append(f'response="{h(f"{ha1}:{nonce}:{ha2}")}"')
    if "algorithm" in params:
        parts.append(f"algorithm={algorithm}")
    if "opaque" in params:
        parts.append(f'opaque="{_quote(params["opaque"])}"')
    return "Digest " + ", ".join(parts)


class RtspConnection:
    """Соединение RTSP с камерой для нескольких запросов DESCRIBE подряд.

    Камеры (Dahua, Hikvision и др.) принимают одноразовое число Digest только на том
    соединении, где его выдали: повтор со входом на новом соединении получил бы отказ,
    будто пароль неверен. Поэтому все запросы идут по одному соединению с растущим CSeq;
    закрытое камерой соединение открывается заново.
    """

    def __init__(self, host: str, port: int, secure: bool, timeout: float) -> None:
        self.host, self.port, self.secure, self.timeout = host, port, secure, timeout
        self._sock: socket.socket | None = None
        self._buffer = b""
        self._cseq = 0
        # Соединение открыто заново: прежнее одноразовое число входа могло устареть.
        self.reconnected = False

    def close(self) -> None:
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
        self._sock = None
        self._buffer = b""

    def _connect(self) -> socket.socket:
        sock = socket.create_connection((self.host, self.port), timeout=self.timeout)
        if self.secure:
            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            try:
                ipaddress.ip_address(self.host)
                name = None
            except ValueError:
                name = self.host
            try:
                sock = context.wrap_socket(sock, server_hostname=name)
            except OSError:
                sock.close()
                raise
        return sock

    def describe(self, url: str, auth: str = "") -> _Reply:
        """DESCRIBE на открытом соединении; закрытое камерой - один повтор на новом."""
        reused = self._sock is not None
        try:
            return self._exchange(url, auth)
        except (ConnectionError, _Closed):
            self.close()
            if not reused:
                raise ConnectionError("Камера закрыла соединение без ответа") from None
            self.reconnected = True
            return self._exchange(url, auth)

    def _exchange(self, url: str, auth: str) -> _Reply:
        if self._sock is None:
            self._sock = self._connect()
        self._cseq += 1
        lines = [f"DESCRIBE {url} RTSP/1.0", f"CSeq: {self._cseq}", "Accept: application/sdp", "User-Agent: dno-tool"]
        if auth:
            lines.append(f"Authorization: {auth}")
        self._sock.sendall(("\r\n".join(lines) + "\r\n\r\n").encode())
        while b"\r\n\r\n" not in self._buffer:
            chunk = self._sock.recv(4096)
            if not chunk:
                raise _Closed()
            self._buffer += chunk
            if len(self._buffer) > _MAX_REPLY:
                raise RtspError("Слишком длинный ответ")
        head, _, self._buffer = self._buffer.partition(b"\r\n\r\n")
        text = head.decode("latin-1").split("\r\n")
        match = re.match(r"RTSP/\d\.\d\s+(\d{3})", text[0] if text else "")
        if not match:
            self.close()
            raise RtspError("Ответ не похож на RTSP")
        server, challenges, length, close = "", [], 0, False
        for line in text[1:]:
            name, _, value = line.partition(":")
            name, value = name.strip().lower(), value.strip()
            if name == "server":
                server = value
            elif name == "www-authenticate":
                challenges.append(value)
            elif name == "content-length" and value.isdigit():
                length = int(value)
            elif name == "connection" and value.lower() == "close":
                close = True
        if length > _MAX_REPLY:
            self.close()
            raise RtspError("Слишком длинный ответ")
        while len(self._buffer) < length:
            chunk = self._sock.recv(4096)
            if not chunk:
                close = True
                break
            self._buffer += chunk
        body, self._buffer = self._buffer[:length], self._buffer[length:]
        if close:
            self.close()
        return _Reply(int(match.group(1)), server, challenges, body.decode("utf-8", "replace"))


class _Closed(Exception):
    """Камера закрыла соединение до ответа."""


def discover_stream(address: str, login: str, password: str, timeout: float,
                    cancelled: Callable[[], bool] = lambda: False, *, plain_login: bool = True) -> DiscoveryResult:
    """Найти путь потока камеры: сначала текущий адрес, затем известные пути.

    `plain_login` - можно ли отвечать на вход Basic (пароль открытым текстом): при поиске по
    подсети хост ещё неизвестен, и пароль ему так не отправляется.
    """
    try:
        scheme, host, port, path = parse_camera_endpoint(address)
    except ValueError as error:
        return DiscoveryResult(ERROR, message=str(error))
    if scheme not in ("rtsp", "rtsps"):
        from core.cameras.streams import discover_other

        return discover_other(scheme, host, port, path, address, login, password, timeout, cancelled)
    secure = scheme == "rtsps"
    authority = f"[{host}]" if ":" in host else host
    candidates: list[StreamPath] = [StreamPath(vendor_of(path), path)]
    seen = {path or "/"}
    for known in KNOWN_PATHS:
        if known.path not in seen:
            seen.add(known.path)
            candidates.append(known)
    ports = [port] if _explicit_port(address) or port != RTSP_PORT else [port, ALT_RTSP_PORT]
    connection = RtspConnection(host, port, secure, timeout)
    try:
        return _search(connection, scheme, authority, host, port, path, ports, address, login, password,
                       candidates, cancelled, plain_login)
    finally:
        connection.close()


def _search(connection: RtspConnection, scheme: str, authority: str, host: str, port: int, path: str,
            ports: list[int], address: str, login: str, password: str, candidates: list[StreamPath],
            cancelled: Callable[[], bool], plain_login: bool) -> DiscoveryResult:
    challenge: tuple[str, dict[str, str]] | None = None
    reordered = False
    failures = tried = last = index = 0
    while index < len(candidates):
        if cancelled():
            return DiscoveryResult(CANCELLED, tried=tried)
        candidate = candidates[index]
        url = f"{scheme}://{authority}:{port}{candidate.path}"
        try:
            connection.reconnected = False
            reply = connection.describe(url, authorization(challenge, login, password, url) if challenge else "")
            retried = False
            attempts = 1
            while reply.status == 401:
                offered = _pick(reply.challenges)
                if not login and not password:
                    return DiscoveryResult(AUTH, tried=tried + 1, message=(
                        "Камера требует логин и пароль: выберите данные для входа в колонке «Авторизация»."))
                if offered is None:
                    return DiscoveryResult(ERROR, tried=tried + 1,
                                           message="Камера предлагает неизвестный способ входа.")
                if offered[0] == "basic" and not plain_login:
                    return DiscoveryResult(AUTH, tried=tried + 1, message=PLAIN_LOGIN_REFUSED)
                # Отказ после входа на том же соединении - неверный пароль; после переподключения число входа
                # могло устареть, но больше трёх попыток на путь не делается.
                if retried and (not connection.reconnected or attempts >= 3):
                    return DiscoveryResult(AUTH, tried=tried + 1, message=(
                        "Камера отклонила логин или пароль. Поиск остановлен, чтобы камера не "
                        "заблокировала учётную запись после нескольких неудачных входов."))
                # Первый вход или устаревшее одноразовое число Digest: одна повторная попытка.
                challenge = offered
                connection.reconnected = False
                reply = connection.describe(url, authorization(challenge, login, password, url))
                attempts += 1
                retried = True
        except (OSError, RtspError) as error:
            if tried == 0:
                if len(ports) > 1 and isinstance(error, ConnectionRefusedError):
                    ports.pop(0)
                    port = connection.port = ports[0]
                    connection.close()
                    continue
                reason = "порт закрыт" if isinstance(error, ConnectionRefusedError) else (
                    "нет ответа" if isinstance(error, TimeoutError) else str(error))
                return DiscoveryResult(UNREACHABLE, message=f"Нет ответа RTSP от {authority}:{port}: {reason}.")
            connection.close()
            failures += 1
            if failures >= 2:
                return DiscoveryResult(ERROR, tried=tried, message=f"Камера перестала отвечать: {error}.")
            index += 1
            continue
        failures = 0
        tried += 1
        last = reply.status
        if reply.status == 200 and re.search(r"^m=video", reply.body, re.MULTILINE | re.IGNORECASE):
            if index == 0 and not _changed_port(address, port):
                return DiscoveryResult(UNCHANGED, address=address, vendor=candidate.vendor, tried=tried,
                                       message="Поток работает по текущему адресу.")
            found = display_address(scheme, host, port, candidate.path)
            label = f"Найден поток {candidate.vendor}" if candidate.vendor else "Найден поток"
            return DiscoveryResult(FOUND, address=found, vendor=candidate.vendor, tried=tried,
                                   message=f"{label}: {found}")
        if not reordered and reply.server:
            # Ответ назвал сервер: пути его производителя - следующими.
            reordered = True
            server = reply.server.lower()
            rest = candidates[index + 1:]
            candidates[index + 1:] = sorted(rest, key=lambda item: not _matches(server, item.hints))
        index += 1
    return DiscoveryResult(NOT_FOUND, tried=tried, message=(
        f"Ни один из известных путей не подошёл (проверено: {tried}, последний ответ камеры: {last})."))


def _changed_port(address: str, port: int) -> bool:
    """Поток нашёлся на запасном порту, а не на порту адреса."""
    try:
        return parse_camera_endpoint(address)[2] != port
    except ValueError:
        return True
