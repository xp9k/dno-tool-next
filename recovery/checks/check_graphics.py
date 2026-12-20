"""Проверка настоящего шрифта, рисования и кликов в initramfs без /dev/fb0."""

import curses
from collections import deque
from types import SimpleNamespace
from unittest.mock import patch

from console import TOOLS
from display import Display
from graphics import Canvas
from menu import Menu
from themes import THEMES


def sample(width, height):
    canvas = Canvas(width, height)
    window = Display.__new__(Display)
    window.canvas = canvas
    window.tty = SimpleNamespace(keypad=lambda flag: None)
    window.fb = SimpleNamespace(
        width=width, height=height, bpp=4, stride=4 * width + 8, start=4, map=bytearray((4 * width + 8) * height + 4)
    )
    window.raw = "BGRX"
    window.last = window.cursor = None
    window.events = deque()
    window.local = lambda: None
    window.erase()
    with patch.object(curses, "has_colors", return_value=False):
        menu = Menu(window)
    menu.next_refresh = float("inf")
    menu.net = ("192.168.10.24/24", "eth0  DHCP", "192.168.10.1", "")
    menu.ram = "6,4 ГиБ из 8,0 ГиБ"
    menu.drives = ["sda         238,0 ГиБ", "sdb          16,0 ГиБ"]
    menu.selection = 1
    menu.header("Обслуживание")
    menu.dashboard(1)
    window.refresh()
    assert window.fb.map[:4] == bytes(4)
    assert window.fb.map[4:7] == bytes.fromhex(canvas.theme.bar[1:])[::-1]
    assert menu.h == canvas.rows and menu.w == canvas.cols
    assert canvas.font.size == max(14, round(min(width // 51, height // 32) * 0.8))
    assert canvas.x0 < 3 * canvas.cw and canvas.y0 < canvas.rh
    assert canvas.image.getpixel((0, canvas.bar)) != canvas.image.getpixel((0, 0))
    assert canvas.image.getpixel((0, height - canvas.bar - 1)) != canvas.image.getpixel((0, height - 1))
    assert len(window.hits) >= len(TOOLS)
    for i, (x, y, right, bottom, _) in enumerate(window.hits[:len(TOOLS)]):
        assert (x, y, right, bottom) == canvas.tool_rect(i)
        assert bottom - y == round(canvas.rh * 1.3)
        assert bottom < height - canvas.bar - 2 * canvas.rh
        if i == 1:
            assert canvas.image.getpixel((right - canvas.cw, (y + bottom) // 2)) == tuple(
                bytes.fromhex(canvas.theme.focus[1:])
            )
    left, top, right, bottom, _ = window.hits[1]
    window.pointer((left + right) // 2, (top + bottom) // 2, 1)
    assert menu.choose("Обслуживание", list(TOOLS), True) == 1
    menu.header("Восстановление из образа")
    menu.put(3, 2, "[####............]  25%", menu.good)
    window.refresh()
    assert window.fb.map[4:7] == bytes.fromhex(canvas.theme.bar[1:])[::-1]
    window.pointer(1, 1, 4)
    assert menu.dialog("Проверка", ["Строка"] * 60, pinned="Будут стёрты: /dev/sda1") == -1
    return menu


if __name__ == "__main__":
    for dimensions in ((800, 600), (1024, 768), (1280, 720), (1280, 800), (1366, 768), (1600, 900),
                       (1920, 1080), (1920, 1200), (2560, 1440), (3840, 2160)):
        sample(*dimensions)
    ui = sample(1280, 800)
    assert len(THEMES) == 10
    for i, theme in enumerate(THEMES):
        keys = [curses.KEY_F6, ord(str((i + 1) % 10)), 10, 10]
        with patch.object(ui.screen.tty, "timeout", create=True), patch.object(
            ui.screen.tty, "getch", side_effect=keys, create=True
        ):
            assert ui.choose("Обслуживание", list(TOOLS), True) == 1
        assert ui.screen.canvas.theme == theme
        assert ui.screen.fb.map[4:7] == bytes.fromhex(theme.bar[1:])[::-1]
    with patch.object(ui.screen, "getch", side_effect=[curses.KEY_RIGHT, curses.KEY_BACKSPACE]):
        ui.choose_theme(1)
    assert ui.screen.canvas.theme == THEMES[-1]
    print("DNO Recovery graphics OK")
