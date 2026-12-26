"""Поиск видеопотоков хоста: RTSP, HTTP (MJPEG, HLS) и RTMP.

`scan_host` проверяет хост, о котором ничего не известно (сканер подсети): сначала открытые
порты, затем по каждому - известные пути. Первый найденный поток - итог хоста: RTSP даёт
основной поток камеры, HTTP нужен камерам и программам без RTSP, у RTMP путь угадать нельзя,
поэтому сообщается только сам сервер.

Чужим хостам пароль камер открытым текстом (Basic) не отправляется, вход пробуется один раз на
хост, а веб-серверу, который просит вход на любой странице (роутер, принтер), - ни разу.
`discover_other` - то же для одной камеры с адресом http://, https:// или rtmp://: её адрес и
данные для входа задал человек, поэтому Basic разрешён.
"""

from __future__ import annotations

import http.client
import os
import socket
import ssl
from dataclasses import dataclass, replace
from typing import Callable

from core.cameras.discovery import (AUTH, CANCELLED, ERROR, FOUND, NOT_FOUND, PLAIN_LOGIN_REFUSED, UNCHANGED,
                                    UNREACHABLE, DiscoveryResult, StreamPath, _pick, authorization, discover_stream,
                                    display_address)
from core.scanner.scanner_transport import tcp_open_ports

# Итог хоста без единого сервера потоков (остальные итоги - core/cameras/discovery.py).
NONE = "none"

RTSP_PORTS = (554, 8554, 10554)
HTTP_PORTS = (80, 8080, 81, 8081, 8888)
RTMP_PORTS = (1935,)
SCAN_PORTS = RTSP_PORTS + HTTP_PORTS + RTMP_PORTS

# Потоки HTTP камер и программ, самые распространённые - первыми.
HTTP_PATHS: tuple[StreamPath, ...] = (
    StreamPath("Axis", "/axis-cgi/mjpg/video.cgi"),
    StreamPath("Dahua", "/cgi-bin/mjpg/video.cgi?channel=1&subtype=1"),
    StreamPath("Hikvision", "/ISAPI/Streaming/channels/102/httpPreview"),
    StreamPath("mjpg-streamer", "/?action=stream"),
    StreamPath("ESP32-CAM", "/stream"),
    StreamPath("IP Webcam", "/video"),
    StreamPath("Foscam", "/videostream.cgi"),
    StreamPath("Panasonic", "/nphMotionJpeg?Resolution=640x480&Quality=Standard"),
    StreamPath("Panasonic", "/cgi-bin/mjpeg"),
    StreamPath("D-Link", "/video/mjpg.cgi"),
    StreamPath("D-Link", "/mjpeg.cgi"),
    StreamPath("D-Link", "/video.cgi"),
    StreamPath("Vivotek", "/video.mjpg"),
    StreamPath("", "/mjpg/video.mjpg"),
    StreamPath("", "/mjpeg"),
    StreamPath("", "/stream.mjpg"),
    StreamPath("", "/index.m3u8"),
    StreamPath("", "/live.m3u8"),
    StreamPath("", "/stream.m3u8"),
    StreamPath("", "/live/index.m3u8"),
    StreamPath("", "/hls/stream.m3u8"),
    StreamPath("", "/hls/live.m3u8"),
    StreamPath("", "/"),
)


@dataclass
class _HttpReply:
    status: int
    content_type: str
    challenges: list[str]
    head: bytes = b""


class _HttpClient:
    """Запросы GET без чтения тела: у потока оно не кончается. На каждый запрос своё соединение."""

    def __init__(self, scheme: str, host: str, port: int, timeout: float) -> None:
        self.scheme, self.host, self.port, self.timeout = scheme, host, port, timeout

    def get(self, path: str, auth: str = "") -> _HttpReply:
        if self.scheme == "https":
            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            connection: http.client.HTTPConnection = http.client.HTTPSConnection(
                self.host, self.port, timeout=self.timeout, context=context)
        else:
            connection = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)
        headers = {"User-Agent": "dno-tool", "Accept": "*/*", "Connection": "close"}
        if auth:
            headers["Authorization"] = auth
        try:
            connection.request("GET", path, headers=headers)
            with connection.getresponse() as reply:
                kind = (reply.getheader("Content-Type") or "").split(";")[0].strip().lower()
                # Плейлист часто отдают без своего типа: его узнают по первой строке.
                head = reply.read(16) if reply.status == 200 and path.partition("?")[0].endswith(".m3u8") else b""
                return _HttpReply(reply.status, kind, reply.headers.get_all("WWW-Authenticate") or [], head)
        finally:
            connection.close()


def _stream_kind(reply: _HttpReply) -> str:
    """Вид потока по ответу; пусто - обычная страница."""
    if reply.status != 200:
        return ""
    if reply.content_type == "multipart/x-mixed-replace":
        return "MJPEG"
    if "mpegurl" in reply.content_type or reply.head.startswith(b"#EXTM3U"):
        return "HLS"
    return "HTTP" if reply.content_type.startswith("video/") else ""


def _reason(error: Exception) -> str:
    if isinstance(error, ConnectionRefusedError):
        return "порт закрыт"
    return "нет ответа" if isinstance(error, TimeoutError) else str(error) or type(error).__name__


def _search_http(scheme: str, host: str, port: int, candidates: list[StreamPath], login: str, password: str,
                 timeout: float, cancelled: Callable[[], bool], *, trusted: bool) -> DiscoveryResult:
    """Перебор путей HTTP. trusted - адрес камеры задал человек, иначе хост найден сканером."""
    client = _HttpClient(scheme, host, port, timeout)
    tried = failures = 0

    def result(status: str, path: str, message: str, vendor: str = "", kind: str = "HTTP") -> DiscoveryResult:
        return DiscoveryResult(status, display_address(scheme, host, port, path), vendor, message, tried, kind)

    if not trusted:
        # Вход на случайный путь: сервер закрыт целиком, это не признак камеры и пароль ему не нужен.
        try:
            if client.get(f"/dno-{os.urandom(6).hex()}").status == 401:
                return DiscoveryResult(NONE, message="Веб-сервер требует вход на всех страницах.", kind="HTTP")
        except (OSError, http.client.HTTPException, ValueError) as error:
            return DiscoveryResult(UNREACHABLE, message=f"Нет ответа HTTP: {_reason(error)}.", kind="HTTP")
    last = 0
    for candidate in candidates:
        if cancelled():
            return DiscoveryResult(CANCELLED, tried=tried, kind="HTTP")
        path = candidate.path
        try:
            reply = client.get(path)
            if reply.status == 401:
                offered = _pick(reply.challenges)
                if not login and not password:
                    return result(AUTH, path, "Камера требует логин и пароль: выберите данные для входа.",
                                  candidate.vendor)
                if offered is None:
                    return result(ERROR, path, "Камера предлагает неизвестный способ входа.", candidate.vendor)
                if offered[0] == "basic" and not trusted:
                    return result(AUTH, path, PLAIN_LOGIN_REFUSED, candidate.vendor)
                # Одноразовое число Digest только что выдано: второй отказ - неверный пароль.
                reply = client.get(path, authorization(offered, login, password, path, "GET"))
                if reply.status == 401:
                    return result(AUTH, path, "Камера отклонила логин или пароль. Поиск остановлен, чтобы камера не "
                                              "заблокировала учётную запись после нескольких неудачных входов.",
                                  candidate.vendor)
        except (OSError, http.client.HTTPException, ValueError) as error:
            failures += 1
            if tried == 0 and (trusted or failures >= 2):
                return DiscoveryResult(UNREACHABLE, message=f"Нет ответа HTTP от {host}:{port}: {_reason(error)}.",
                                       kind="HTTP")
            if failures >= 2:
                return result(ERROR, "", f"Камера перестала отвечать: {_reason(error)}.")
            continue
        failures = 0
        tried += 1
        last = reply.status
        kind = _stream_kind(reply)
        if kind:
            found = display_address(scheme, host, port, path)
            label = f"Найден поток {kind}" + (f" ({candidate.vendor})" if candidate.vendor else "")
            return DiscoveryResult(FOUND, found, candidate.vendor, f"{label}: {found}", tried, kind)
    return DiscoveryResult(NOT_FOUND, tried=tried, kind="HTTP", message=(
        f"Ни один из известных путей HTTP не подошёл (проверено: {tried}, последний ответ камеры: {last})."))


def _rtmp_answers(host: str, port: int, timeout: float) -> bool:
    """Рукопожатие RTMP: на C0 и C1 сервер отвечает S0 (версия 3) и S1 той же длины."""
    try:
        with socket.create_connection((host, port), timeout=timeout) as sock:
            sock.sendall(b"\x03" + bytes(8) + os.urandom(1528))
            received = b""
            while len(received) < 1537:
                chunk = sock.recv(4096)
                if not chunk:
                    return False
                received += chunk
            return received[0] == 3
    except OSError:
        return False


def discover_other(scheme: str, host: str, port: int, path: str, address: str, login: str, password: str,
                   timeout: float, cancelled: Callable[[], bool] = lambda: False) -> DiscoveryResult:
    """Проверить адрес http://, https:// или rtmp:// камеры и подобрать путь HTTP."""
    if scheme == "rtmp":
        if _rtmp_answers(host, port, timeout):
            return DiscoveryResult(UNCHANGED, address, message=(
                "Сервер RTMP отвечает. Путь потока RTMP не подбирается: проверьте его кнопкой «Проверить камеру»."),
                tried=1, kind="RTMP")
        return DiscoveryResult(UNREACHABLE, message=f"Нет ответа RTMP от {host}:{port}.", kind="RTMP")
    candidates = [StreamPath(next((known.vendor for known in HTTP_PATHS if known.path == path), ""), path or "/")]
    candidates += [known for known in HTTP_PATHS if known.path != candidates[0].path]
    result = _search_http(scheme, host, port, candidates, login, password, timeout, cancelled, trusted=True)
    if result.status == FOUND and result.address == display_address(scheme, host, port, path or "/"):
        return replace(result, status=UNCHANGED, address=address, message="Поток работает по текущему адресу.")
    # Адрес в остальных итогах - только у найденного потока: окно подставляет его в строку камеры.
    return result if result.status == FOUND else replace(result, address="")


def scan_host(host: str, login: str, password: str, timeout: float, connect_timeout: float,
              cancelled: Callable[[], bool] = lambda: False) -> DiscoveryResult:
    """Найти видеопоток хоста.

    Итог: `found` с адресом для камеры, `auth` или `not_found` с адресом сервера потоков (вход не
    удался, путь неизвестен), `none` - серверов потоков нет, `cancelled`.
    """
    best = DiscoveryResult(NONE, message="Видеопотоков не найдено.", kind="")
    if cancelled():
        return replace(best, status=CANCELLED)
    ports = tcp_open_ports(host, SCAN_PORTS, connect_timeout)
    for port in RTSP_PORTS:
        if port not in ports:
            continue
        server = display_address("rtsp", host, port, "")
        result = discover_stream(f"{host}:{port}", login, password, timeout, cancelled, plain_login=False)
        if result.status == FOUND:
            return result
        if result.status == UNCHANGED:
            return replace(result, status=FOUND, address=server, message=f"Найден поток: {server}")
        if result.status == CANCELLED:
            return result
        if result.status == AUTH:
            if not login and not password:
                result.message = "Камера требует логин и пароль: выберите данные для входа и повторите поиск."
            return replace(result, address=server)
        # Порт открыт, но ответа RTSP не было ни одного: это не сервер потоков.
        if result.tried and best.status == NONE:
            best = replace(result, address=server)
    for port in HTTP_PORTS:
        if port not in ports:
            continue
        result = _search_http("http", host, port, list(HTTP_PATHS), login, password, timeout, cancelled, trusted=False)
        if result.status in (FOUND, CANCELLED):
            return result
        if result.status == AUTH:
            return result if best.status == NONE else best
    for port in RTMP_PORTS:
        if port in ports and best.status == NONE and not cancelled() and _rtmp_answers(host, port, timeout):
            address = display_address("rtmp", host, port, "")
            best = DiscoveryResult(NOT_FOUND, address, message=(
                "Отвечает сервер RTMP. Путь потока подобрать нельзя: допишите его в адрес камеры."), tried=1, kind="RTMP")
    return best
