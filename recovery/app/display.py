"""Вывод в fbdev и события мыши. Клавиатуру и ввод UTF-8 по-прежнему обслуживает curses."""

from __future__ import annotations

import curses
import fcntl
import os
import struct
import time
from collections import deque
from contextlib import ExitStack, suppress
from pathlib import Path
from typing import Any

import screen
from graphics import Canvas
from PIL import ImageDraw

KDSETMODE = 0x4B3A
KD_TEXT, KD_GRAPHICS = 0, 1
EVENT = struct.Struct("llHHi")


class Display:
    """Адаптер окна консоли. Нажатия относятся только к зонам текущего кадра."""

    def __init__(self, tty: Any, stack: ExitStack) -> None:
        self.tty = tty
        self.fb = fb = screen.Framebuffer(writable=True)
        stack.callback(fb.close)
        if (
            fb.map is None
            or fb.channels not in ((0, 1, 2), (2, 1, 0))
            or (
                fb.stride < fb.width * fb.bpp
                or fb.start + (fb.height - 1) * fb.stride + fb.width * fb.bpp > len(fb.map)
            )
        ):
            raise ValueError("Нет доступа к кадру для записи")
        self.raw = ("RGB" if fb.channels[0] == 0 else "BGR") + ("X" if fb.bpp == 4 else "")
        self.canvas = Canvas(fb.width, fb.height)
        self.delay = -1
        self.last: Any = None
        self.events: deque[tuple[int, int, int]] = deque(maxlen=64)
        self.mice: dict[Path, int] = {}
        self.scan = 0.0
        self.cursor: tuple[int, int] | None = None
        self.erase()
        fd = os.open("/dev/tty0", os.O_RDWR)
        stack.callback(os.close, fd)
        tty.refresh()
        fcntl.ioctl(fd, KDSETMODE, KD_GRAPHICS)
        stack.callback(fcntl.ioctl, fd, KDSETMODE, KD_TEXT)
        stack.callback(self.close_mice)
        self.refresh()
        screen.pointer = self.pointer
        stack.callback(setattr, screen, "pointer", None)

    def close_mice(self) -> None:
        for fd in self.mice.values():
            os.close(fd)

    def pointer(self, x: int, y: int, button: int) -> None:
        self.events.append((x, y, button))

    def local(self) -> None:
        """Подключение USB и PS/2 на ходу, только устройства с относительными осями X и Y."""
        if time.monotonic() >= self.scan:
            self.scan = time.monotonic() + 2
            for dev in Path("/dev/input").glob("event*"):
                if dev in self.mice:
                    continue
                with suppress(OSError, ValueError, IndexError):
                    caps = Path("/sys/class/input") / dev.name / "device/capabilities/rel"
                    if int(caps.read_text().split()[-1], 16) & 3 == 3:
                        self.mice[dev] = os.open(dev, os.O_RDONLY | os.O_NONBLOCK)
        x, y = self.cursor or (self.fb.width // 2, self.fb.height // 2)
        for dev, fd in list(self.mice.items()):
            try:
                packet = os.read(fd, EVENT.size * 128)
            except BlockingIOError:
                continue
            except OSError:
                packet = b""
            if not packet:
                os.close(self.mice.pop(dev))
                continue
            for _, _, kind, code, value in EVENT.iter_unpack(packet):
                if kind == 2 and code == 0:
                    x = min(self.fb.width - 1, max(0, x + value))
                elif kind == 2 and code == 1:
                    y = min(self.fb.height - 1, max(0, y + value))
                elif kind == 2 and code == 8:
                    self.pointer(x, y, 8 if value > 0 else 16)
                elif kind == 1 and value == 1 and code in (272, 273):
                    self.pointer(x, y, 1 if code == 272 else 4)
                elif kind == 0 and code == 0:
                    self.pointer(x, y, 0)

    def getmaxyx(self) -> tuple[int, int]:
        return self.canvas.rows, self.canvas.cols

    def erase(self) -> None:
        self.commands: list[tuple[int, int, str, int]] = []
        self.hits: list[tuple[int, int, int, int, int]] = []
        self.dashboard: tuple[Any, ...] | None = None

    def hit(self, row: int, col: int, cells: int, key: int) -> None:
        c = self.canvas
        x, y = c.x0 + col * c.cw, c.y0 + row * c.rh
        length, height = cells * c.cw, c.rh
        if self.dashboard:
            height = (c.rows - 8) * c.rh // 12
            y = c.y0 + 4 * c.rh + (row - 5 - (c.rows - 22) // 3) * height
            x, length = c.x0, (c.cols // 2 - 2) * c.cw
        self.hits.append((x, y, x + length, y + height, key))

    def addstr(self, row: int, col: int, value: str, style: int) -> None:
        self.commands.append((row, col, value, style))
        if row == self.canvas.rows - 1:
            for label, key in (
                ("Esc", 27),
                ("Enter", 10),
                ("F2", curses.KEY_F2),
                ("F4", curses.KEY_F4),
                ("F9", curses.KEY_F9),
                ("F10", curses.KEY_F10),
                ("PgUp", curses.KEY_PPAGE),
                ("PgDn", curses.KEY_NPAGE),
                ("Пробел", 32),
                ("F5", curses.KEY_F5),
                ("F6", curses.KEY_F6),
                ("←  Пред.", curses.KEY_LEFT),
                ("→  След.", curses.KEY_RIGHT),
            ):
                start = value.find(label)
                if start >= 0:
                    end = value.find("    ", start)
                    self.hits.append(
                        (
                            self.canvas.x0 + start * self.canvas.cw,
                            self.canvas.y0 + row * self.canvas.rh,
                            self.canvas.x0 + (end if end > start else len(value.rstrip())) * self.canvas.cw,
                            self.fb.height,
                            key,
                        )
                    )

    def blit(self, rect: tuple[int, int, int, int], cursor: bool = False) -> None:
        fb = self.fb
        x, y, right, _bottom = rect
        image = self.canvas.image
        if rect != (0, 0, fb.width, fb.height):
            image = image.crop(rect)
        if cursor:
            p = self.canvas.rh
            ImageDraw.Draw(image).polygon(
                [(0, 0), (0, p), (p // 4, p * 3 // 4), (p * 2 // 3, p * 2 // 3)],
                fill="#ffffff",
                outline="#07111d",
                width=2,
            )
        buf = image.tobytes("raw", self.raw)
        offset = fb.start + y * fb.stride + x * fb.bpp
        width = (right - x) * fb.bpp
        if width == fb.stride:
            fb.map[offset : offset + len(buf)] = buf
        else:
            for pos in range(0, len(buf), width):
                fb.map[offset : offset + width] = buf[pos : pos + width]
                offset += fb.stride

    def draw_cursor(self, x: int, y: int, show: bool) -> None:
        size = self.canvas.rh + 1
        self.blit((x, y, min(self.fb.width, x + size), min(self.fb.height, y + size)), show)

    def refresh(self) -> None:
        frame = self.commands, self.dashboard, self.canvas.theme
        if frame != self.last:
            self.canvas.paint(self.commands, self.dashboard)
            bottom = self.fb.height
            if self.last and self.last[2] == self.canvas.theme:
                # Для часов и бегущей строки на 4К копируем только верхнюю полосу.
                old, home, _ = self.last
                if (
                    home
                    and self.dashboard
                    and home[:2] == self.dashboard[:2]
                    and home[3:] == self.dashboard[3:]
                    and old[-1] == self.commands[-1]
                ):
                    bottom = self.canvas.y0 + 3 * self.canvas.rh
                elif (
                    not home
                    and not self.dashboard
                    and len(self.commands) >= 3
                    and self.commands[2][0] == 0
                    and old[3:] == self.commands[3:]
                    and old[:2] == self.commands[:2]
                ):
                    bottom = self.canvas.y0 + 2 * self.canvas.rh
            self.blit((0, 0, self.fb.width, bottom))
            self.last = frame
            if self.cursor:
                self.draw_cursor(*self.cursor, True)

    def keypad(self, flag: bool) -> None:
        self.tty.keypad(flag)

    def timeout(self, delay: int) -> None:
        self.delay = delay

    def mouse_key(self) -> int | None:
        self.local()
        while self.events:
            x, y, button = self.events.popleft()
            if self.cursor != (x, y) and (button or not self.events):
                if self.cursor:
                    self.draw_cursor(*self.cursor, False)
                self.cursor = (x, y)
                self.draw_cursor(x, y, True)
            if button & 4:
                return 27
            if button & 24:
                return curses.KEY_PPAGE if button & 8 else curses.KEY_NPAGE
            if button & 1:
                for left, top, right, bottom, key in reversed(self.hits):
                    if left <= x < right and top <= y < bottom:
                        return key
        return None

    def read(self, wide: bool) -> Any:
        self.refresh()
        until = time.monotonic() + self.delay / 1000
        while True:
            key = self.mouse_key()
            if key is not None:
                return chr(key) if wide and key < 256 else key
            self.tty.timeout(35 if self.delay < 0 else min(35, max(0, int((until - time.monotonic()) * 1000))))
            if wide:
                with suppress(curses.error):
                    return self.tty.get_wch()
            else:
                code = self.tty.getch()
                if code != -1:
                    return code
            if self.delay >= 0 and time.monotonic() >= until:
                return -1

    def getch(self) -> int:
        return int(self.read(False))

    def get_wch(self) -> Any:
        return self.read(True)
