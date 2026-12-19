"""Экран консоли DNO Recovery для ядра: сервер RFB поверх кадрового буфера.

Кадр - /dev/fb0 (консоль fbcon, на которой рисует меню), ввод - клавиши, переведённые в
последовательности терминала linux и вставленные в очередь ввода консоли (TIOCSTI): меню читает их
так же, как клавиатуру компьютера. Подключение - TLS 1.3 на порту VNC хоста (тот же порт, что у kmsvnc
системы и экрана установщика ISO: окно программы просто переподключается) с взаимной проверкой
сертификатов (Recovery и ядро из профиля). События мыши получает графическое меню.
"""

from __future__ import annotations

import mmap
import os
import socket
import ssl
import struct
import threading
import time
import zlib
from pathlib import Path
from typing import Any, Callable

# Порт по умолчанию; профиль Recovery задаёт порт VNC хоста (screen_port).
CONSOLE_PORT = 5900
NAME = b"DNO Recovery"
# Сколько раз в секунду сервер смотрит на кадр, пока клиент ждёт изменений.
POLL = 0.1
# Полоса строк и ширина плитки при поиске изменений.
BAND = 16
TILE = 64
MAX_CLIENTS = 4
ENC_RAW = 0
ENC_ZLIB = 6
FBIOGET_VSCREENINFO = 0x4600
FBIOGET_FSCREENINFO = 0x4602
TIOCSTI = 0x5412

# Номер порта, на котором сервер принимает ядро (0 - не запущен): его видит ядро в agent-status.
listening = 0
error = ""
pointer: Callable[[int, int, int], None] | None = None


class Framebuffer:
    """Кадровый буфер: размер, шаг строки и положение каналов RGB в байтах пикселя."""

    def __init__(self, path: str = "/dev/fb0", *, writable: bool = False) -> None:
        import fcntl

        self.fd = os.open(path, os.O_RDWR if writable else os.O_RDONLY)
        try:
            var = bytearray(160)
            fcntl.ioctl(self.fd, FBIOGET_VSCREENINFO, var)
            fix = bytearray(80)
            fcntl.ioctl(self.fd, FBIOGET_FSCREENINFO, fix)
            (self.width, self.height, _xv, yvirtual, xoffset, yoffset, bpp) = struct.unpack_from("<7I", var, 0)
            red, green, blue = (struct.unpack_from("<I", var, 32 + 12 * i)[0] for i in range(3))
            self.stride = struct.unpack_from("<I", fix, 48)[0]
            size = self.stride * max(yvirtual, self.height)
        except OSError:
            os.close(self.fd)
            raise
        self.setup(bpp, (red, green, blue), self.stride * yoffset + xoffset * (bpp // 8), size, writable=writable)

    @classmethod
    def from_file(cls, path: str, width: int, height: int, stride: int, bpp: int = 32,
                  offsets: tuple[int, int, int] = (16, 8, 0)) -> "Framebuffer":
        """Буфер из обычного файла (проверка без кадрового буфера)."""
        self = cls.__new__(cls)
        self.fd = os.open(path, os.O_RDONLY | getattr(os, "O_BINARY", 0))
        self.width, self.height, self.stride = width, height, stride
        self.setup(bpp, offsets, 0, stride * height, mapped=False)
        return self

    def setup(self, bpp: int, offsets: tuple[int, int, int], start: int, size: int, mapped: bool = True,
              writable: bool = False) -> None:
        if bpp not in (24, 32) or any(o % 8 for o in offsets):
            os.close(self.fd)
            raise ValueError(f"Формат кадра {bpp} бит не поддерживается")
        self.bpp = bpp // 8
        self.channels = tuple(o // 8 for o in offsets)
        self.start = start
        self.map: Any = None
        if mapped:
            try:
                self.map = mmap.mmap(self.fd, size, mmap.MAP_SHARED,
                                     mmap.PROT_READ | (mmap.PROT_WRITE if writable else 0))
            except (OSError, ValueError):
                self.map = None

    def rows(self, top: int, bottom: int) -> bytes:
        """Строки кадра [top, bottom) как есть, с шагом stride."""
        begin, end = self.start + top * self.stride, self.start + bottom * self.stride
        if self.map is not None:
            return self.map[begin:end]
        if hasattr(os, "pread"):
            return os.pread(self.fd, end - begin, begin)
        os.lseek(self.fd, begin, os.SEEK_SET)
        return os.read(self.fd, end - begin)

    def close(self) -> None:
        if self.map is not None:
            self.map.close()
        os.close(self.fd)


class PixelFormat:
    """Формат пикселя клиента: 32 бита, каналы по 8 бит в целых байтах."""

    def __init__(self, data: bytes) -> None:
        (bpp, _depth, big, true_color, rmax, gmax, bmax, rshift, gshift, bshift) = struct.unpack(">BBBBHHHBBB3x", data)
        if bpp != 32 or not true_color or (rmax, gmax, bmax) != (255, 255, 255) \
                or any(s % 8 or s > 24 for s in (rshift, gshift, bshift)):
            raise ValueError("Клиент запросил формат пикселя, который консоль не отдаёт (нужны 32 бита)")
        self.bytes = tuple((3 - s // 8) if big else s // 8 for s in (rshift, gshift, bshift))


def server_format(fb: Framebuffer) -> bytes:
    """Формат кадра по умолчанию: 32 бита, порядок байтов от младшего, каналы как в буфере."""
    shifts = [8 * c for c in fb.channels] if fb.bpp == 4 else [16, 8, 0]
    return struct.pack(">BBBBHHHBBB3x", 32, 24, 0, 1, 255, 255, 255, *shifts)


def convert(fb: Framebuffer, data: bytes, x: int, width: int, top: int, bottom: int, out: PixelFormat) -> bytes:
    """Пиксели прямоугольника в формате клиента (перестановка байтов срезами, без цикла по пикселям)."""
    line = width * fb.bpp
    rows = b"".join(data[(y - top) * fb.stride + x * fb.bpp:(y - top) * fb.stride + x * fb.bpp + line]
                    for y in range(top, bottom))
    if fb.bpp == 4 and out.bytes == fb.channels:
        return rows
    result = bytearray(width * (bottom - top) * 4)
    for source, target in zip(fb.channels, out.bytes):
        result[target::4] = rows[source::fb.bpp]
    return bytes(result)


# Клавиши X11 -> последовательности терминала linux (их ждёт меню, TERM=linux).
SPECIAL = {
    0xff08: b"\x7f", 0xff09: b"\t", 0xfe20: b"\x1b[Z", 0xff0d: b"\r", 0xff8d: b"\r", 0xff1b: b"\x1b",
    0xff50: b"\x1b[1~", 0xff57: b"\x1b[4~", 0xff51: b"\x1b[D", 0xff52: b"\x1b[A", 0xff53: b"\x1b[C",
    0xff54: b"\x1b[B", 0xff55: b"\x1b[5~", 0xff56: b"\x1b[6~", 0xff63: b"\x1b[2~", 0xffff: b"\x1b[3~",
    0xff95: b"\x1b[1~", 0xff9c: b"\x1b[4~", 0xff96: b"\x1b[D", 0xff97: b"\x1b[A", 0xff98: b"\x1b[C",
    0xff99: b"\x1b[B", 0xff9a: b"\x1b[5~", 0xff9b: b"\x1b[6~", 0xff9e: b"\x1b[2~", 0xff9f: b"\x1b[3~",
    0xffbe: b"\x1b[[A", 0xffbf: b"\x1b[[B", 0xffc0: b"\x1b[[C", 0xffc1: b"\x1b[[D", 0xffc2: b"\x1b[[E",
    0xffc3: b"\x1b[17~", 0xffc4: b"\x1b[18~", 0xffc5: b"\x1b[19~", 0xffc6: b"\x1b[20~", 0xffc7: b"\x1b[21~",
    0xffc8: b"\x1b[23~", 0xffc9: b"\x1b[24~",
    0xffaa: b"*", 0xffab: b"+", 0xffad: b"-", 0xffae: b".", 0xffaf: b"/", 0xff80: b" ",
    **{0xffb0 + i: str(i).encode() for i in range(10)},
}
CONTROL = (0xffe3, 0xffe4)
ALT = (0xffe9, 0xffea, 0xffe7, 0xffe8)


def key_char(keysym: int) -> str:
    """Символ клавиши или пустая строка."""
    if 0x20 <= keysym <= 0x7e or 0xa0 <= keysym <= 0xff:
        return chr(keysym)
    if 0x6a1 <= keysym <= 0x6ff:
        try:
            return bytes([keysym - 0x600]).decode("koi8_r")
        except (UnicodeDecodeError, LookupError):
            return ""
    if 0x01000100 <= keysym <= 0x0110ffff:
        return chr(keysym - 0x01000000)
    return ""


class Keyboard:
    """Состояние модификаторов и перевод нажатий в байты для консоли."""

    def __init__(self, write: Callable[[bytes], None]) -> None:
        self.write = write
        self.control: set[int] = set()
        self.alt: set[int] = set()

    def event(self, down: bool, keysym: int) -> None:
        for keys, held in ((CONTROL, self.control), (ALT, self.alt)):
            if keysym in keys:
                (held.add if down else held.discard)(keysym)
                return
        if not down:
            return
        data = SPECIAL.get(keysym)
        if data is None:
            char = key_char(keysym)
            if not char:
                return
            if self.control and char.isascii() and char.isalpha():
                data = bytes([ord(char.lower()) & 0x1f])
            else:
                data = char.encode("utf-8")
        if self.alt and not data.startswith(b"\x1b"):
            data = b"\x1b" + data
        self.write(data)


def console_input(fd: int = 0) -> Callable[[bytes], None]:
    """Вставка байтов в очередь ввода терминала меню (нужен CAP_SYS_ADMIN: Recovery работает от root)."""
    import fcntl

    def write(data: bytes) -> None:
        for byte in data:
            fcntl.ioctl(fd, TIOCSTI, bytes([byte]))
    return write


def read_exact(sock: Any, size: int) -> bytes:
    data = b""
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise ConnectionError("Клиент отключился")
        data += chunk
    return data


class Session:
    """Одно подключение ядра: рукопожатие RFB 3.8 без пароля, кадры по запросам клиента."""

    def __init__(self, sock: Any, fb: Framebuffer, keys: Callable[[bytes], None]) -> None:
        self.sock = sock
        self.fb = fb
        self.keyboard = Keyboard(keys)
        self.buttons = 0
        self.format = PixelFormat(server_format(fb))
        self.zlib = False
        self.stream = zlib.compressobj(6)
        self.wanted = threading.Condition()
        self.request: tuple[bool, int, int, int, int] | None = None
        self.closed = False
        self.previous: list[bytes | None] = [None] * ((fb.height + BAND - 1) // BAND)
        self.send_lock = threading.Lock()

    def handshake(self) -> None:
        self.sock.sendall(b"RFB 003.008\n")
        version = read_exact(self.sock, 12)
        if not version.startswith(b"RFB 003."):
            raise ConnectionError("Не клиент RFB")
        if int(version[8:11]) >= 7:
            self.sock.sendall(b"\x01\x01")
            if read_exact(self.sock, 1) != b"\x01":
                raise ConnectionError("Клиент не выбрал вход без пароля")
            if int(version[8:11]) >= 8:
                self.sock.sendall(struct.pack(">I", 0))
        else:
            self.sock.sendall(struct.pack(">I", 1))
        read_exact(self.sock, 1)
        self.sock.sendall(struct.pack(">HH", self.fb.width, self.fb.height) + server_format(self.fb)
                          + struct.pack(">I", len(NAME)) + NAME)

    def serve(self) -> None:
        self.handshake()
        reader = threading.Thread(target=self.read_loop, name="screen-input", daemon=True)
        reader.start()
        try:
            self.update_loop()
        finally:
            with self.wanted:
                self.closed = True
                self.wanted.notify_all()

    def read_loop(self) -> None:
        try:
            while True:
                kind = read_exact(self.sock, 1)[0]
                if kind == 0:
                    data = read_exact(self.sock, 19)[3:]
                    with self.wanted:
                        self.format = PixelFormat(data)
                        self.previous = [None] * len(self.previous)
                elif kind == 2:
                    count = struct.unpack(">xH", read_exact(self.sock, 3))[0]
                    encodings = struct.unpack(">%di" % count, read_exact(self.sock, 4 * count))
                    self.zlib = ENC_ZLIB in encodings
                elif kind == 3:
                    incremental, x, y, w, h = struct.unpack(">BHHHH", read_exact(self.sock, 9))
                    with self.wanted:
                        self.request = (bool(incremental), x, y, w, h)
                        self.wanted.notify_all()
                elif kind == 4:
                    down, keysym = struct.unpack(">B2xI", read_exact(self.sock, 7))
                    self.keyboard.event(bool(down), keysym)
                elif kind == 5:
                    buttons, x, y = struct.unpack(">BHH", read_exact(self.sock, 5))
                    handler = pointer
                    if handler and x < self.fb.width and y < self.fb.height:
                        handler(x, y, buttons & ~self.buttons)
                    self.buttons = buttons
                elif kind == 6:
                    length = struct.unpack(">3xi", read_exact(self.sock, 7))[0]
                    read_exact(self.sock, min(abs(length), 1 << 24))
                else:
                    raise ConnectionError(f"Неизвестное сообщение клиента {kind}")
        except (OSError, ValueError, struct.error, ConnectionError):
            pass
        finally:
            with self.wanted:
                self.closed = True
                self.wanted.notify_all()

    def update_loop(self) -> None:
        while True:
            with self.wanted:
                while self.request is None and not self.closed:
                    self.wanted.wait(1)
                if self.closed:
                    return
                incremental = self.request[0]
                fmt = self.format
            rects = self.changes(not incremental, fmt)
            if not rects:
                time.sleep(POLL)
                continue
            with self.wanted:
                self.request = None
            self.send(rects)

    def changes(self, full: bool, fmt: PixelFormat) -> list[tuple[int, int, int, int, bytes]]:
        """Изменившиеся прямоугольники (x, y, ширина, высота, пиксели клиента) по полосам и плиткам."""
        fb = self.fb
        rects = []
        for index in range(len(self.previous)):
            top = index * BAND
            bottom = min(top + BAND, fb.height)
            data = fb.rows(top, bottom)
            old = self.previous[index]
            if not full and old == data:
                continue
            self.previous[index] = data
            spans = [(0, fb.width)] if full or old is None or len(old) != len(data) else self.dirty(old, data, bottom - top)
            for left, right in spans:
                rects.append((left, top, right - left, bottom - top,
                              convert(fb, data, left, right - left, top, bottom, fmt)))
        return rects

    def dirty(self, old: bytes, new: bytes, rows: int) -> list[tuple[int, int]]:
        """Плитки полосы, в которых что-то изменилось, слитые в отрезки по ширине."""
        fb = self.fb
        spans: list[tuple[int, int]] = []
        for left in range(0, fb.width, TILE):
            right = min(left + TILE, fb.width)
            a, b = left * fb.bpp, right * fb.bpp
            if any(old[r * fb.stride + a:r * fb.stride + b] != new[r * fb.stride + a:r * fb.stride + b]
                   for r in range(rows)):
                if spans and spans[-1][1] == left:
                    spans[-1] = (spans[-1][0], right)
                else:
                    spans.append((left, right))
        return spans

    def send(self, rects: list[tuple[int, int, int, int, bytes]]) -> None:
        out = [struct.pack(">BxH", 0, len(rects))]
        for x, y, w, h, pixels in rects:
            if self.zlib:
                packed = self.stream.compress(pixels) + self.stream.flush(zlib.Z_SYNC_FLUSH)
                out.append(struct.pack(">HHHHiI", x, y, w, h, ENC_ZLIB, len(packed)) + packed)
            else:
                out.append(struct.pack(">HHHHi", x, y, w, h, ENC_RAW) + pixels)
        with self.send_lock:
            self.sock.sendall(b"".join(out))


def serve_connection(sock: Any, fb: Framebuffer, keys: Callable[[bytes], None]) -> None:
    """Подключение до отключения клиента; ошибки только завершают его."""
    try:
        Session(sock, fb, keys).serve()
    except (OSError, ValueError, ConnectionError, struct.error):
        pass
    finally:
        try:
            sock.close()
        except OSError:
            pass


def run(context: ssl.SSLContext, fb: Framebuffer, keys: Callable[[bytes], None], port: int = CONSOLE_PORT,
        address: str = "0.0.0.0", ready: Callable[[int], None] | None = None) -> None:
    """Принимать ядро на порту, пока жив процесс меню. Число подключений ограничено."""
    global listening
    slots = threading.BoundedSemaphore(MAX_CLIENTS)
    with socket.create_server((address, port), backlog=4, reuse_port=False) as server:
        listening = server.getsockname()[1]
        if ready:
            ready(listening)
        while True:
            raw, _peer = server.accept()
            if not slots.acquire(blocking=False):
                raw.close()
                continue

            def handle(raw: socket.socket = raw) -> None:
                try:
                    raw.settimeout(10)
                    sock = context.wrap_socket(raw, server_side=True)
                    sock.settimeout(None)
                    serve_connection(sock, fb, keys)
                except (OSError, ValueError):
                    raw.close()
                finally:
                    slots.release()

            threading.Thread(target=handle, name="screen-client", daemon=True).start()


def start(context: ssl.SSLContext, record: Callable[[str], None] = lambda text: None, port: int = CONSOLE_PORT) -> None:
    """Сервер экрана консоли в фоне. Без кадрового буфера (текстовый режим VGA) экрана нет."""
    global error

    def main() -> None:
        global error
        try:
            fb = Framebuffer()
        except (OSError, ValueError) as problem:
            error = f"Экран консоли недоступен: {problem}"
            record(error)
            return
        try:
            run(context, fb, console_input(), port,
                ready=lambda listened: record(f"Экран консоли для сервера: TCP {listened} (TLS)"))
        except OSError as problem:
            error = f"Экран консоли: {problem}"
            record(error)

    if Path("/dev/fb0").exists():
        threading.Thread(target=main, name="console-screen", daemon=True).start()
    else:
        error = "Экран консоли недоступен: нет кадрового буфера"
