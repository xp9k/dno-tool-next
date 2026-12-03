"""Поддельные экраны компьютеров для снимков руководства (scripts/doc_screens.ps1).

Каждый адрес отдаёт по VNC свой рабочий стол (картинка Pillow): учитель - пустой рабочий стол,
ученики - браузер, документ, терминал, экран входа. Протокол и вход - поддельный kmsvnc
из tests/rfb_server.py, кадр - картинка, уменьшенная до запрошенного размера.

Запуск: python doc_desktops.py <пароль> <адрес:порт:экран> ... (закрытие stdin - выход).
"""

from __future__ import annotations

import socket
import struct
import sys
import threading
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))
from rfb_server import FakeKmsvnc  # noqa: E402

W, H = 1280, 720
PANEL = 40


def font(size: int, bold: bool = False, mono: bool = False):
    names = ("consola.ttf", "DejaVuSansMono.ttf") if mono else (("segoeuib.ttf" if bold else "segoeui.ttf"), "DejaVuSans.ttf")
    for name in names:
        for base in (Path("C:/Windows/Fonts"), Path("/usr/share/fonts/TTF")):
            if (base / name).exists():
                return ImageFont.truetype(str(base / name), size)
    return ImageFont.load_default(size)


def wallpaper(top, bottom) -> Image.Image:
    img = Image.new("RGB", (W, H))
    draw = ImageDraw.Draw(img)
    for y in range(H):
        t = y / H
        draw.line([(0, y), (W, y)], fill=tuple(int(a + (b - a) * t) for a, b in zip(top, bottom)))
    # Мягкие волны поверх градиента.
    for i, alpha in enumerate((40, 28)):
        layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        ImageDraw.Draw(layer).ellipse([-300 + i * 500, 380 - i * 90, 1100 + i * 500, 1200], fill=(255, 255, 255, alpha))
        img.paste(layer, (0, 0), layer)
    return img


def panel(img: Image.Image, tasks: list[str], active: int) -> None:
    draw = ImageDraw.Draw(img)
    draw.rectangle([0, H - PANEL, W, H], fill=(32, 36, 44))
    draw.ellipse([10, H - PANEL + 8, 34, H - 8], fill=(61, 174, 233))
    x = 56
    for i, title in enumerate(tasks):
        if i == active:
            draw.rectangle([x, H - PANEL + 4, x + 180, H - 4], fill=(60, 66, 80))
            draw.line([x, H - 3, x + 180, H - 3], fill=(61, 174, 233), width=3)
        draw.rounded_rectangle([x + 8, H - PANEL + 11, x + 26, H - 11], 3, fill=(120, 180, 230))
        draw.text((x + 34, H - PANEL + 10), title, font=font(14), fill=(230, 232, 236))
        x += 190
    draw.text((W - 60, H - PANEL + 10), "10:42", font=font(15), fill=(230, 232, 236))


def window(img: Image.Image, box, title: str, body=(250, 250, 250)) -> tuple[int, int, int, int]:
    draw = ImageDraw.Draw(img)
    x0, y0, x1, y1 = box
    shadow = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    ImageDraw.Draw(shadow).rounded_rectangle([x0 + 6, y0 + 8, x1 + 6, y1 + 8], 8, fill=(0, 0, 0, 70))
    img.paste(shadow, (0, 0), shadow)
    draw.rounded_rectangle(box, 6, fill=(45, 50, 60))
    draw.text((x0 + 14, y0 + 6), title, font=font(15), fill=(235, 236, 240))
    for i, color in enumerate(((237, 21, 21), (253, 188, 75), (39, 174, 96))):
        draw.ellipse([x1 - 76 + i * 24, y0 + 9, x1 - 62 + i * 24, y0 + 23], fill=color)
    draw.rectangle([x0 + 1, y0 + 32, x1 - 1, y1 - 1], fill=body)
    return x0 + 1, y0 + 32, x1 - 1, y1 - 1


def lines(draw, x, y, width, count, step=22, color=(150, 156, 166), seed=0) -> int:
    for i in range(count):
        part = 0.55 + ((i * 37 + seed * 11) % 40) / 100
        draw.rounded_rectangle([x, y, x + int(width * part), y + 8], 4, fill=color)
        y += step
    return y


def desktop() -> Image.Image:
    """Рабочий стол без окон: обои, значки и панель."""
    img = Image.new("RGB", (W, H))
    draw = ImageDraw.Draw(img)
    top, bottom = (16, 42, 84), (38, 120, 170)
    for y in range(H):
        t = y / H
        draw.line([(0, y), (W, y)], fill=tuple(int(a + (b - a) * t) for a, b in zip(top, bottom)))
    # Обои: полупрозрачные грани, как у стандартных обоев Plasma.
    layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    shapes = ImageDraw.Draw(layer)
    for poly, color in (
        ([(520, 0), (1280, 0), (1280, 420)], (90, 180, 230, 70)),
        ([(760, 720), (1280, 260), (1280, 720)], (20, 60, 110, 90)),
        ([(300, 720), (900, 160), (1180, 720)], (120, 200, 240, 45)),
        ([(0, 520), (420, 300), (640, 720), (0, 720)], (10, 30, 70, 80)),
        ([(860, 0), (1280, 0), (1280, 140)], (200, 235, 255, 50)),
    ):
        shapes.polygon(poly, fill=color)
    img.paste(Image.alpha_composite(img.convert("RGBA"), layer.filter(ImageFilter.GaussianBlur(2))).convert("RGB"))
    draw = ImageDraw.Draw(img)
    icons = (("Домашняя папка", (253, 188, 75)), ("Корзина", (180, 190, 205)), ("Документы", (253, 188, 75)),
             ("Браузер", (61, 174, 233)), ("Офис", (39, 174, 96)), ("Терминал", (45, 50, 60)))
    for i, (title, color) in enumerate(icons):
        x, y = 34, 24 + i * 100
        draw.rounded_rectangle([x + 14, y, x + 62, y + 48], 8, fill=color)
        if "папка" in title or title == "Документы":
            draw.rounded_rectangle([x + 14, y - 6, x + 36, y + 6], 4, fill=color)
        label = font(14)
        width = draw.textlength(title, font=label)
        draw.text((x + 38 - width / 2 + 1, y + 57), title, font=label, fill=(0, 0, 0))
        draw.text((x + 38 - width / 2, y + 56), title, font=label, fill=(255, 255, 255))
    panel(img, [], -1)
    return img


def browser() -> Image.Image:
    img = wallpaper((60, 40, 100), (150, 90, 160))
    x0, y0, x1, y1 = window(img, (60, 30, 1220, 660), "Сети и протоколы - Браузер", body=(255, 255, 255))
    draw = ImageDraw.Draw(img)
    draw.rectangle([x0, y0, x1, y0 + 44], fill=(240, 242, 246))
    draw.rounded_rectangle([x0 + 90, y0 + 9, x1 - 120, y0 + 35], 13, fill=(255, 255, 255), outline=(205, 208, 214))
    draw.text((x0 + 108, y0 + 12), "https://edu.example.org/lessons/networks", font=font(15), fill=(80, 86, 96))
    draw.rectangle([x0, y0 + 44, x1, y0 + 120], fill=(39, 110, 190))
    draw.text((x0 + 60, y0 + 62), "Школьная энциклопедия", font=font(30, bold=True), fill=(255, 255, 255))
    draw.text((x0 + 60, y0 + 150), "Модель OSI", font=font(32, bold=True), fill=(30, 34, 40))
    lines(draw, x0 + 60, y0 + 210, 640, 12, step=24, seed=1)
    draw.rectangle([x1 - 380, y0 + 150, x1 - 60, y0 + 400], fill=(225, 236, 248))
    for i, color in enumerate(((231, 76, 60), (230, 126, 34), (241, 196, 15), (46, 204, 113), (52, 152, 219), (155, 89, 182))):
        draw.rectangle([x1 - 350, y0 + 170 + i * 36, x1 - 90, y0 + 198 + i * 36], fill=color)
    panel(img, ["Браузер", "Файлы"], 0)
    return img


def document() -> Image.Image:
    img = wallpaper((20, 90, 80), (90, 170, 140))
    x0, y0, x1, y1 = window(img, (140, 40, 1140, 650), "Реферат.odt - Текстовый редактор", body=(214, 218, 224))
    draw = ImageDraw.Draw(img)
    draw.rectangle([x0, y0, x1, y0 + 40], fill=(242, 243, 245))
    for i in range(12):
        draw.rounded_rectangle([x0 + 14 + i * 34, y0 + 9, x0 + 38 + i * 34, y0 + 31], 4, fill=(190, 196, 206))
    page = (x0 + 200, y0 + 60, x1 - 200, y1)
    draw.rectangle(page, fill=(255, 255, 255))
    draw.text((page[0] + 70, page[1] + 50), "Реферат", font=font(30, bold=True), fill=(30, 34, 40))
    draw.text((page[0] + 70, page[1] + 95), "Устройство локальной сети", font=font(20), fill=(90, 96, 110))
    y = lines(draw, page[0] + 70, page[1] + 150, 460, 8, seed=2)
    lines(draw, page[0] + 70, y + 20, 460, 7, seed=5)
    panel(img, ["Реферат.odt", "Браузер"], 0)
    return img


def terminal() -> Image.Image:
    img = wallpaper((50, 50, 60), (110, 110, 130))
    x0, y0, x1, y1 = window(img, (180, 80, 1100, 600), "student@pc-03: ~ - Терминал", body=(24, 26, 32))
    draw = ImageDraw.Draw(img)
    mono = font(17, mono=True)
    text = [
        ("student@pc-03:~$ ", "ping -c 3 192.168.1.1"),
        ("", "PING 192.168.1.1 56(84) bytes of data."),
        ("", "64 bytes from 192.168.1.1: icmp_seq=1 ttl=64 time=0.41 ms"),
        ("", "64 bytes from 192.168.1.1: icmp_seq=2 ttl=64 time=0.38 ms"),
        ("", "64 bytes from 192.168.1.1: icmp_seq=3 ttl=64 time=0.40 ms"),
        ("", "3 packets transmitted, 3 received, 0% packet loss"),
        ("student@pc-03:~$ ", "ip -br addr"),
        ("", "lo        UNKNOWN   127.0.0.1/8"),
        ("", "enp3s0    UP        192.168.1.43/24"),
        ("student@pc-03:~$ ", ""),
    ]
    y = y0 + 16
    for prompt, rest in text:
        draw.text((x0 + 16, y), prompt, font=mono, fill=(39, 174, 96))
        offset = draw.textlength(prompt, font=mono)
        draw.text((x0 + 16 + offset, y), rest, font=mono, fill=(220, 224, 230))
        y += 26
    draw.rectangle([x0 + 16 + offset, y - 24, x0 + 26 + offset, y - 6], fill=(220, 224, 230))
    panel(img, ["Терминал", "Файлы"], 0)
    return img


def login() -> Image.Image:
    img = wallpaper((25, 35, 65), (40, 80, 130)).filter(ImageFilter.GaussianBlur(6))
    draw = ImageDraw.Draw(img)
    draw.text((W // 2 - 70, 90), "10:42", font=font(64), fill=(255, 255, 255))
    draw.text((W // 2 - 110, 175), "четверг, 3 декабря", font=font(24), fill=(220, 226, 236))
    draw.ellipse([W // 2 - 60, 270, W // 2 + 60, 390], fill=(200, 210, 225))
    draw.ellipse([W // 2 - 24, 292, W // 2 + 24, 340], fill=(120, 135, 160))
    draw.pieslice([W // 2 - 46, 345, W // 2 + 46, 430], 180, 360, fill=(120, 135, 160))
    draw.text((W // 2 - 40, 405), "student", font=font(24), fill=(255, 255, 255))
    draw.rounded_rectangle([W // 2 - 150, 455, W // 2 + 150, 495], 6, fill=(255, 255, 255))
    draw.text((W // 2 - 136, 463), "Пароль", font=font(18), fill=(150, 156, 166))
    return img


SCREENS = {"desktop": desktop, "browser": browser, "document": document, "terminal": terminal, "login": login}


class DesktopVnc(FakeKmsvnc):
    """Поддельный kmsvnc на заданном адресе с картинкой вместо двух половин."""

    def __init__(self, address: str, image: Image.Image, **kwargs):
        super().__init__(full=image.size, **kwargs)
        self.address, self.image = address, image
        self._frames: dict[tuple[int, int], bytes] = {}
        self._frames_lock = threading.Lock()

    def __enter__(self):
        self._listener = socket.socket()
        self._listener.bind((self.address, self._port))
        self._listener.listen(8)
        self.port = self._listener.getsockname()[1]
        threading.Thread(target=self._serve, daemon=True).start()
        return self

    def frame(self, size: tuple[int, int]) -> bytes:
        with self._frames_lock:
            if size not in self._frames:
                image = self.image if size == self.image.size else self.image.resize(size, Image.LANCZOS)
                self._frames[size] = image.convert("RGB").tobytes("raw", "BGRX")
            return self._frames[size]

    def _sender(self, conn, state, send):
        try:
            while not self._closed:
                with state.cond:
                    while not self._closed and state.alive and state.want is None:
                        state.cond.wait(0.05)
                    if self._closed or not state.alive:
                        return
                    width, height = state.size
                    if state.resize_pending:
                        state.resize_pending = False
                        body = struct.pack(">BBH", 0, 0, 1) + struct.pack(">HHHHi", 0, 0, width, height, -223)
                        resize = True
                    else:
                        incremental = state.want == 1
                        state.want = None
                        resize = False
                if resize:
                    state.sent = None
                    send(body)
                    continue
                if incremental and state.sent == (width, height):
                    # Экран не меняется: снимку по запросу - один пиксель, живому окну - ничего.
                    if state.on_demand:
                        send(struct.pack(">BBH", 0, 0, 1) + struct.pack(">HHHHi", 0, 0, 1, 1, 0)
                             + self.frame((width, height))[:4])
                    continue
                state.sent = (width, height)
                send(struct.pack(">BBH", 0, 0, 1) + struct.pack(">HHHHi", 0, 0, width, height, 0)
                     + self.frame((width, height)))
        except OSError:
            pass


if __name__ == "__main__":
    password, specs = sys.argv[1], sys.argv[2:]
    servers = []
    for spec in specs:
        address, port, screen = spec.split(":")
        # Версия 3 понимает и снимок миниатюр, и живое окно VNC.
        server = DesktopVnc(address, SCREENS[screen](), port=int(port), password=password, version=3)
        servers.append(server.__enter__())
    try:
        sys.stdin.read()
    except OSError:
        pass
