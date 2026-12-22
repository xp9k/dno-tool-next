"""Графика Recovery. Позиции консоли остаются общими с текстовым режимом."""

from __future__ import annotations

import re
from pathlib import Path
from typing import Any

from PIL import Image, ImageDraw, ImageFont
from console import (SEPARATED, TOOL_CLEANUP, TOOL_DISKS, TOOL_EFI, TOOL_GRUB, TOOL_IMAGES, TOOL_INSTALL, TOOL_JOURNAL,
                     TOOL_KEYS, TOOL_NETWORK, TOOL_REBOOT, TOOL_SMART)
from themes import THEMES


class Canvas:
    """Рисование в памяти без обращения к устройствам ввода и вывода."""

    def __init__(self, width: int, height: int, fonts: str = "/usr/share/fonts") -> None:
        self.width, self.height = width, height
        size = min(width // 51, height // 32)
        if size < 14:
            raise ValueError("Недостаточное разрешение экрана")

        size = max(14, round(size * 0.8))
        self.bar = round(size * 1.35)

        def load(name: str, pixels: int) -> ImageFont.FreeTypeFont:
            return ImageFont.truetype(
                str(Path(fonts) / f"DejaVuSans{name}.ttf"), pixels, layout_engine=ImageFont.Layout.BASIC
            )

        self.font = load("Mono", size)
        self.sans = load("", size)
        self.bold = load("-Bold", size)
        self.cw = round(self.font.getlength("0"))
        self.rh = round(size * 1.36)
        self.group_gap = round(self.rh * 0.45)
        self.cols = width // self.cw - 4
        self.rows = height // self.rh
        self.x0 = (width - self.cols * self.cw) // 2
        self.y0 = (height - self.rows * self.rh) // 2
        self.theme = THEMES[0]
        self.image = Image.new("RGB", (width, height), self.theme.bg)
        self.draw = ImageDraw.Draw(self.image)
        self.styles: dict[int, str] = {}

    def text(self, x: int, y: int, value: str, color: str, font: ImageFont.FreeTypeFont, room: int) -> None:
        """Ограничение по пикселям для длинных названий и пропорциональных шрифтов."""
        if room <= 0:
            return
        if font.getlength(value) > room:
            lo, hi = 0, len(value)
            while lo < hi:
                n = (lo + hi + 1) // 2
                if font.getlength(value[:n] + "…") <= room:
                    lo = n
                else:
                    hi = n - 1
            value = value[:lo] + "…"
        self.draw.text((x, y), value, fill=color, font=font, anchor="lm")

    def header(self, name: str, clock: str) -> None:
        d, w, h = self.draw, self.cw, self.rh
        x, y = self.x0, self.bar // 2
        t = self.theme
        d.rectangle((0, 0, self.width, self.bar - 1), t.bar)
        d.rectangle((0, self.height - self.bar, self.width, self.height), t.bar)
        r = self.bar * 35 // 100
        box = (x, y - r, x + 2 * r, y + r)
        shadow = t.blend(t.heading, t.bar, 48)
        for a in range(0, 360, 45):
            d.arc(box, a - 22, a + 23, t.heading if a % 90 == 0 else shadow, max(3, r // 2))
        self.text(x + 4 * w, y, "DNO Recovery", "#ffffff", self.bold, 16 * w)
        self.text(x + 21 * w, y, name, t.heading, self.sans, (self.cols - 41) * w)
        self.text(x + (self.cols - 18) * w, y, clock.strip(), t.blend("#ffffff", t.bar, 85), self.font, 18 * w)

    def icon(self, number: int, x: int, y: int, color: str) -> None:
        """Пиктограммы в координатах от 0 до 16 относительно угла значка."""
        scale = self.rh / 23
        stroke = max(1, round(scale * 1.4))
        d = self.draw

        def points(*coords: int) -> list[tuple[int, int]]:
            return [(x + round((a - 8) * scale), y + round((b - 8) * scale)) for a, b in zip(coords[::2], coords[1::2])]

        def line(*coords: int) -> None:
            d.line(points(*coords), color, stroke, joint="curve")

        if number == TOOL_INSTALL:
            line(8, 0, 8, 11)
            line(3, 6, 8, 11, 13, 6)
            line(1, 11, 1, 15, 15, 15, 15, 11)
        elif number == TOOL_IMAGES:
            line(4, 12, 4, 1, 15, 1, 15, 12, 4, 12)
            line(1, 4, 1, 15, 12, 15)
        elif number == TOOL_DISKS:
            line(0, 9, 3, 2, 13, 2, 16, 9, 16, 14, 0, 14, 0, 9, 16, 9)
            line(3, 12, 5, 12)
        elif number == TOOL_EFI:
            d.rectangle(points(3, 3, 13, 13), outline=color, width=stroke)
            for i in (5, 8, 11):
                line(i, 0, i, 3)
                line(i, 13, i, 16)
                line(0, i, 3, i)
                line(13, i, 16, i)
        elif number == TOOL_GRUB:
            d.rectangle(points(0, 2, 16, 14), outline=color, width=stroke)
            line(3, 5, 6, 8, 3, 11)
            line(8, 11, 13, 11)
        elif number == TOOL_SMART:
            line(0, 9, 4, 9, 6, 1, 10, 15, 12, 9, 16, 9)
        elif number == TOOL_JOURNAL:
            for i in (3, 8, 13):
                line(1, i, 3, i)
                line(6, i, 15, i)
        elif number == TOOL_CLEANUP:
            line(1, 4, 15, 4)
            line(6, 4, 6, 1, 10, 1, 10, 4)
            line(3, 4, 4, 15, 12, 15, 13, 4)
        elif number == TOOL_NETWORK:
            line(2, 12, 2, 9, 14, 9, 14, 12)
            line(8, 4, 8, 9)
            for a, b in ((8, 2), (2, 14), (14, 14)):
                d.rectangle(points(a - 2, b - 2, a + 2, b + 2), outline=color, width=stroke)
        elif number == TOOL_REBOOT:
            d.arc(points(1, 1, 15, 15), 185, 512, color, stroke)
            line(0, 1, 1, 7, 6, 5)
        else:
            d.arc(points(1, 1, 15, 15), -55, 235, color, stroke)
            line(8, 0, 8, 8)

    def tool_rect(self, index: int) -> tuple[int, int, int, int]:
        """Общие границы выделения и зоны нажатия, без промежутков между группами."""
        step = round(self.rh * 1.3)
        offset = self.group_gap * sum(index >= n for n in SEPARATED)
        top = self.bar + 2 * self.rh + index * step + offset
        return self.x0, top, self.x0 + (self.cols // 2 - 2) * self.cw, top + step

    def home(self, data: tuple[Any, ...]) -> None:
        t = self.theme
        index, tools, status, good, net, ram, disks, task = data
        ip, interface, gateway, error = net
        d, w, h = self.draw, self.cw, self.rh
        x = self.x0
        middle = x + self.cols // 2 * w
        right = middle + 3 * w
        room = self.width - x - right - w
        base = self.bar + 2 * h
        end = self.height - self.bar - 2 * h
        menu_bottom = self.tool_rect(len(tools) - 1)[3]
        panel_bottom = min(end - h // 3, max(menu_bottom, base + (9 + max(1, len(disks))) * h) + h // 2)
        d.rounded_rectangle((middle, base - h // 2, self.width - x, panel_bottom), h // 3, t.panel)
        self.text(x + w, self.bar + 3 * h // 4, "ИНСТРУМЕНТЫ", t.accent, self.bold, middle - x)
        self.text(
            middle, self.bar + 3 * h // 4, status, t.good if good else t.warning if error else t.ink, self.sans, room + 4 * w
        )
        for i, (name, _) in enumerate(tools):
            left, top, edge, bottom = self.tool_rect(i)
            cy = (top + bottom) // 2
            color = t.selected if i == index else t.ink
            if i == index:
                d.rounded_rectangle((left, top, edge - 1, bottom - 1), h // 5, t.focus)
                d.rectangle((left, top + 2, left + max(3, w // 3), bottom - 3), t.accent)
            if i in SEPARATED:
                line = top - self.group_gap // 2
                d.line((x + w, line, middle - 3 * w, line), t.line)
            self.text(x + 2 * w, cy, TOOL_KEYS[i], t.selected if i == index else t.muted, self.font, 2 * w)
            self.icon(i, x + 5 * w, cy, t.selected if i == index else t.muted)
            self.text(x + 8 * w, cy, name, color, self.bold if i == index else self.sans, middle - x - 11 * w)
        items = [
            ("ПОДКЛЮЧЕНИЕ", t.accent),
            (interface or "Нет Ethernet", t.ink),
            (ip or "Нет IPv4", t.ink if ip else t.warning),
            (error or "Шлюз  " + (gateway or "нет"), t.warning if error else t.muted),
            ("", t.muted),
            ("СВОБОДНО ОЗУ", t.accent),
            (ram, t.ink),
            ("", t.muted),
            ("НАКОПИТЕЛИ   " + str(len(disks)), t.accent),
        ]
        if task:
            items[5:8] = [("ОБРАЗЫ И КОПИРОВАНИЕ", t.accent), (task, t.ink), ("", t.muted)]
        items.extend((disk, t.ink) for disk in disks or ["Диски не обнаружены"])
        count = (end - base - h // 2) // h
        if len(items) > count:
            items[count - 1] = ("Ещё в разделе «Диски»", t.muted)
        for i, (value, color) in enumerate(items[:count]):
            self.text(right, base + i * h + h // 2, value, color, self.bold if i in (0, 5, 8) else self.font, room)
        d.line((x, end, self.width - x, end), t.line)

    def paint(self, commands: list[tuple[int, int, str, int]], dashboard: tuple[Any, ...] | None) -> None:
        """Команды кадра. Виджеты диалога и списков занимают те же строки, что их зоны нажатия."""
        d, w, h = self.draw, self.cw, self.rh
        t = self.theme
        d.rectangle((0, 0, self.width, self.height), t.bg)
        name = next((s.partition("/")[2].strip() for y, x, s, _ in commands if y == 0 and x == 5), "")
        clock = next((s for y, x, s, _ in commands if y == 0 and x == self.cols - 19), "")
        self.header(name, clock)
        if dashboard:
            self.home(dashboard)
            second_line = any(row == self.rows - 2 and text.strip() for row, _, text, _ in commands)
        palette = {
            "accent": t.accent,
            "bright": t.ink,
            "warn": t.warning,
            "good": t.good,
            "bar": "#ffffff",
            "title": t.selected,
        }
        for row, col, raw, style in commands:
            if row == 0 or (dashboard and row < self.rows - 3):
                continue
            x, y = self.x0 + col * w, self.y0 + row * h
            if row == self.rows - 1:
                y = self.height - (self.bar + h) // 2
            elif dashboard:
                # Подсказка занимает одну или две строки над нижней полосой.
                y = self.height - self.bar - (self.rows - 1 - row) * h
                if row == self.rows - 3 and not second_line:
                    y += h // 2
            kind = self.styles.get(style, "")
            value = raw.rstrip()
            color = palette.get(kind, t.muted)
            width = len(raw) * w
            if kind.startswith("part:"):
                fs = kind[5:]
                fill = t.partition(fs)
                color = t.selected if fs == "selected" else t.ink
                d.rectangle((x, y, x + width - 1, y + h - 1), fill, outline=color if fs == "selected" else None)
            elif kind == "title" or (value.startswith("[ ") and value.endswith(" ]")):
                d.rounded_rectangle(
                    (x, y, x + width - 1, y + h - 1),
                    max(2, h // 7),
                    t.focus if kind == "title" else t.panel,
                    outline=t.accent if kind == "title" else t.line,
                )
            elif kind == "warn" and value:
                d.rectangle((x - w, y, x + width, y + h - 1), t.risk)
            elif value == "│":
                d.line((x + w // 2, y, x + w // 2, y + h), t.line)
                continue
            meter = re.fullmatch(r"\[[#.]+\]\s*(\d+)%", value)
            if meter:
                length = width - 6 * w
                d.rectangle((x, y + h // 4, x + length, y + 3 * h // 4), t.line)
                filled = int(meter[1]) * length // 100
                if filled:
                    d.rectangle((x, y + h // 4, x + filled - 1, y + 3 * h // 4), t.accent)
                x += length + w
                value = meter[1] + "%"
            self.text(x, y + h // 2, value, color, self.font, self.width - x)
