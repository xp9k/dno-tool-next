"""Цвета графической консоли. Порядок тем соответствует клавишам 1..9, 0."""

from __future__ import annotations

from typing import NamedTuple


class Theme(NamedTuple):
    name: str
    bg: str
    panel: str
    bar: str
    ink: str
    muted: str
    accent: str
    focus: str
    selected: str
    heading: str
    good: str
    warning: str
    risk: str

    def blend(self, color: str, base: str, percent: int) -> str:
        """Подмешиваем цвет к фону для разделителей, значка и схемы диска."""
        channels = []
        for pos in (1, 3, 5):
            a = int(color[pos : pos + 2], 16)
            b = int(base[pos : pos + 2], 16)
            channels.append(f"{(a * percent + b * (100 - percent)) // 100:02x}")
        return "#" + "".join(channels)

    @property
    def line(self) -> str:
        return self.blend(self.muted, self.bg, 40)

    def partition(self, fs: str) -> str:
        if fs == "selected":
            return self.focus
        color = {"vfat": "#ec9a1a", "ext4": "#388dec", "ntfs": "#a16ae9", "xfs": "#d2588c", "btrfs": "#39a875"}
        return self.blend(color[fs], self.bg, 26) if fs in color else self.panel


# Имя, фон, панель, полосы, текст, вторичный текст, акцент, выделение, текст выделения,
# заголовок на полосе, успех, предупреждение и его фон.
# fmt: off
THEMES = (
    Theme("Графит",   "#151618", "#202226", "#292b30", "#f7f6f2", "#bec2c9", "#ffc268",
          "#ffc268", "#231704", "#ffc268", "#8ce3a8", "#ffb9a2", "#48241f"),
    Theme("Кобальт",  "#0b1325", "#121f39", "#193c98", "#f0f5ff", "#b3c7e9", "#8abaff",
          "#2859d0", "#ffffff", "#dce9ff", "#7ee6ba", "#ffe191", "#472d19"),
    Theme("Аврора",   "#181329", "#251f3d", "#332855", "#f6f1ff", "#cec4e4", "#ccaaff",
          "#53378c", "#ffffff", "#e0c3ff", "#8beac9", "#ffcf9b", "#4b2836"),
    Theme("Малахит",  "#091b18", "#102d26", "#194138", "#edf9f1", "#b0d1bf", "#b5ed83",
          "#b5ed83", "#0c2b1d", "#c5f49e", "#8ee4bf", "#ffd099", "#492b1b"),
    Theme("Терракота", "#231715", "#332421", "#482e29", "#fff4e8", "#e4c4ae", "#ff9e7d",
          "#763829", "#fff5e7", "#ffc0a3", "#bde497", "#ffe198", "#55351b"),
    Theme("Арктика",  "#f4f7fc", "#e3ebf8", "#183769", "#132849", "#425779", "#164dba",
          "#164dba", "#ffffff", "#bfdbff", "#09683f", "#95291c", "#ffe3da"),
    Theme("Песок",    "#fbf5e7", "#efe6d2", "#473322", "#352a20", "#635746", "#904008",
          "#994712", "#fffaf2", "#ffda93", "#34611d", "#911d13", "#ffdfca"),
    Theme("Шалфей",   "#eef4ed", "#dae8dc", "#1a453b", "#132e27", "#3c574f", "#00634c",
          "#11604b", "#ffffff", "#baf3cc", "#286121", "#95280c", "#ffe4ca"),
    Theme("Сакура",   "#fff6f9", "#f6e5ed", "#58233f", "#361d31", "#705268", "#a01a55",
          "#9b2054", "#ffffff", "#ffcde0", "#166046", "#8b2013", "#ffe2d4"),
    Theme("Контраст", "#000000", "#151515", "#242424", "#ffffff", "#dedede", "#ffffff",
          "#ffffff", "#000000", "#ffffff", "#91ff9d", "#ffec6e", "#391d08"),
)
# fmt: on
