"""Текстовый интерфейс Recovery. Рисование не требует доступа к содержимому дисков."""

from __future__ import annotations

import curses
import re
import textwrap
import time
from pathlib import Path
from typing import Any

import agent
import journal
import remote_clone as host
from core.hosts.partitions.model import size_text

TOOLS = (
    ("Установка МОС", "Запуск установщика из памяти: образ ISO с сервера по сети, DVD, USB "
                      "с записанным ISO или файл ISO на разделе."),
    ("Образы и копирование", "Сохранить образ, восстановить разделы или скопировать их на другой диск."),
    ("Диски и разделы", "Просмотр разметки, проверка и изменение файловых систем."),
    ("Загрузка UEFI", "Порядок загрузки, создание, правка и удаление записей UEFI с обзором файлов ESP, "
                      "следующая загрузка, восстановление записей по файлам EFI."),
    ("Меню GRUB", "Меню загрузки установленной системы: пункт по умолчанию, время ожидания, параметры ядра, "
                  "загрузка один раз, пересборка меню."),
    ("Диагностика SMART", "Состояние накопителей, оборудование компьютера и проверка сети."),
    ("Журнал операций", "События текущего сеанса, этапы операций и ошибки. Новые записи сверху."),
    ("Очистка", "Удалить журналы прошлых сеансов, копии настроек GRUB и предыдущую версию Recovery."),
    ("Настройки сети", "Выберите Ethernet и получите адрес по DHCP или задайте IPv4 вручную."),
    ("Перезагрузка", "Завершить Recovery и перезагрузить компьютер по настройкам UEFI."),
    ("Выключение", "Завершить Recovery и отключить питание компьютера."),
)
# Бегущая строка (Console.ticker): пауза в начале круга, шаг сдвига в секундах и разделитель повторов.
TICKER_HOLD = 2.0
TICKER_STEP = 0.2
TICKER_GAP = "   *   "
# Номера пунктов TOOLS. Разделители рисуются перед пунктами из SEPARATED.
(TOOL_INSTALL, TOOL_IMAGES, TOOL_DISKS, TOOL_EFI, TOOL_GRUB, TOOL_SMART, TOOL_JOURNAL, TOOL_CLEANUP, TOOL_NETWORK,
 TOOL_REBOOT, TOOL_POWEROFF) = range(11)
# Клавиши пунктов: верхний ряд клавиатуры слева направо, после десятого («0») - «-».
TOOL_KEYS = "1234567890-"
SEPARATED = (TOOL_EFI, TOOL_JOURNAL, TOOL_REBOOT)
CLICK = 0x110000
BACK_KEYS = (27, 8, 127, curses.KEY_BACKSPACE)


class Back(Exception):
    """Пользователь отменил ввод."""


def network_info() -> tuple[str, str, str, str]:
    """Адрес активной карты, способ настройки, шлюз и состояние линии."""
    routes = host.ip_json(["-4", "route", "show", "default"])
    default = routes[0] if routes else {}
    cards = [c for c in host.ip_json(["addr", "show"]) if c.get("link_type") == "ether"]
    cards.sort(key=lambda c: (c.get("operstate") != "UP", c.get("ifname") != agent.active_dev,
                              c.get("ifname") != default.get("dev")))
    for card in cards:
        dev = card["ifname"]
        for addr in card.get("addr_info", []):
            if addr.get("family") == "inet" and addr.get("scope") == "global":
                gateway = next((r.get("gateway", "") for r in routes if r.get("dev") == dev), "")
                mode = agent.address_mode if agent.active_dev == dev else ""
                return (f"{addr['local']}/{addr['prefixlen']}", f"{dev}  {mode}".strip(), gateway,
                        "" if card.get("operstate") == "UP" else "Нет связи по кабелю")
    if not cards:
        return "", "", "", "Нет карты Ethernet"
    return "", cards[0]["ifname"], "", "Настройте сеть (F2)"


def hardware() -> tuple[str, list[str]]:
    """Память и размеры целых физических дисков без запуска blkid."""
    mem = {s.split(":")[0]: int(s.split()[1]) * 1024 for s in host.read_text("/proc/meminfo").splitlines()
           if s.startswith(("MemTotal:", "MemAvailable:"))}
    ram = f"{size_text(mem.get('MemAvailable'))} из {size_text(mem.get('MemTotal'))}"
    disks = []
    for disk in sorted(Path("/sys/block").glob("*")):
        if not (disk / "device").exists() or disk.name.startswith("sr"):
            continue
        sectors = host.read_text(str(disk / "size")).strip()
        if sectors.isdecimal() and int(sectors):
            disks.append(f"{disk.name:<11} {size_text(int(sectors) * 512)}")
    return ram, disks


def transfer_text() -> str:
    """Объём текущего потока образа для строки состояния."""
    way = "передано" if agent.transfer.get("sending") else "принято"
    return f"{way} {size_text(agent.transfer['done'])}"


def clean(text: str) -> str:
    return " ".join(str(text).split())


# Время в начале строки журнала (HH:MM:SS) и дата строки файла сеанса (journal.history).
JOURNAL_TIME = re.compile(r"\d\d:\d\d:\d\d ")
JOURNAL_DATE = re.compile(r"\d{4}-\d\d-\d\d (?=\d\d:\d\d:\d\d )")


def wrap_entry(line: str, width: int) -> list[str]:
    """Строка журнала по ширине width: длинная переносится, продолжение - с отступом под текстом после времени."""
    width = max(8, width)
    text = str(line).replace("\r", " ").replace("\n", " ").expandtabs(4).rstrip()
    indent = " " * 9 if JOURNAL_TIME.match(text) and width >= 30 else "  " if width >= 20 else ""
    return textwrap.wrap(text, width, subsequent_indent=indent, break_on_hyphens=False) or [""]


def journal_rows(lines: list[str], width: int, rows: int) -> list[str]:
    """Строки экрана для колонки журнала: новые записи сверху, длинные переносятся, не больше rows строк."""
    out: list[str] = []
    for line in reversed(lines):
        if len(out) >= rows:
            break
        out += wrap_entry(line, width)
    return out[:max(0, rows)]


class Console:
    def __init__(self, screen: Any) -> None:
        self.screen = screen
        self.selection = 0
        self.next_refresh = 0.0
        self.net = ("", "", "", "")
        self.ram = ""
        self.drives: list[str] = []
        self.colors = curses.has_colors() and curses.COLORS >= 8
        if self.colors:
            for n, (fg, bg) in enumerate(((0, 6), (7, 4), (6, 0), (2, 0), (3, 0), (7, 0)), 1):
                curses.init_pair(n, fg, bg)
        for n, key in enumerate(("title", "bar", "accent", "good", "warn", "bright"), 1):
            color = curses.color_pair(n) if self.colors else (curses.A_REVERSE if n <= 2 else 0)
            setattr(self, key, color | (0 if n == 1 else curses.A_BOLD))
            if hasattr(screen, "canvas"):
                setattr(self, key, n)
                screen.canvas.styles[n] = key
        try:
            curses.curs_set(0)
        except curses.error:
            pass
        self.screen.keypad(True)
        self.frame()

    def frame(self) -> None:
        height, width = self.screen.getmaxyx()
        self.w = width if hasattr(self.screen, "canvas") else min(110, width - 2)
        self.h = height if hasattr(self.screen, "canvas") else min(34, height)
        self.left = (width - self.w) // 2
        self.top = (height - self.h) // 2

    def hit(self, row: int, x: int, width: int, index: int) -> None:
        """Прямое нажатие по пункту меню не ставит лишних клавиш в очередь следующего окна."""
        if hasattr(self.screen, "hit"):
            self.screen.hit(row, x, width, CLICK + index)

    def put(self, y: int, x: int, text: str, style: int = 0, limit: int | None = None) -> None:
        room = min(self.w - x, limit if limit is not None else self.w)
        if room < 1 or x < 0 or y < 0 or y >= self.h:
            return
        text = str(text).replace("\n", " ").replace("\r", " ").expandtabs(4)
        if len(text) > room:
            text = text[:max(0, room - 3)] + "." * min(room, 3)
        try:
            self.screen.addstr(self.top + y, self.left + x, text, style)
        except curses.error:
            pass  # Размер окна мог измениться между getmaxyx и выводом.

    def ticker(self, y: int, x: int, text: str, style: int = 0, limit: int | None = None) -> str:
        """Строка, которая не помещается, бежит по кругу: сначала стоит TICKER_HOLD с, затем сдвигается на знак
        за TICKER_STEP с. Пока она бежит, экран перерисовывается чаще (ожидание клавиши - TICKER_STEP)."""
        room = min(self.w - x, limit if limit is not None else self.w)
        text = clean(text)
        if room < 1 or len(text) <= room:
            self.put(y, x, text, style, limit)
            return text
        loop = text + TICKER_GAP
        cycle = TICKER_HOLD + len(loop) * TICKER_STEP
        shift = max(0, int((time.monotonic() % cycle - TICKER_HOLD) / TICKER_STEP)) % len(loop)
        visible = (loop + loop)[shift:shift + room]
        self.put(y, x, visible, style, room)
        self.screen.timeout(int(TICKER_STEP * 1000))
        return visible

    def line(self, row: int, text: str) -> None:
        self.put(row, 2, text, self.warn)

    def read_key(self, read: Any = None) -> Any:
        """Клавиша (read - get_wch для ввода текста). Пока консоль её ждёт, сервер может перезагрузить или
        выключить компьютер (agent.leave): тогда нажатие уже не выполняется, экран показывает, что происходит."""
        with agent.key_wait():
            key = (read or self.screen.getch)()
        if agent.departing():
            self.header("Завершение Recovery")
            self.line(2, agent.departure())
            self.screen.refresh()
            agent.stay.wait()
        return key

    def header(self, title: str) -> None:
        self.frame()
        self.screen.erase()
        self.put(0, 0, " DNO ", self.title)
        self.put(0, 5, ("  Recovery    /    " + title).ljust(self.w - 5), self.bar)
        if self.w >= 62:
            self.put(0, self.w - 19, f" UEFI   {time.strftime('%H:%M:%S')} ", self.bar)

    def refresh_info(self) -> None:
        if time.monotonic() >= self.next_refresh:
            try:
                self.net = network_info()
                self.ram, self.drives = hardware()
            except (OSError, ValueError, host.OpError, KeyError) as error:
                self.net = ("", "", "", f"Сеть: {error}")
            self.next_refresh = time.monotonic() + 3

    def dashboard(self, index: int, preview_theme: bool = False) -> None:
        self.refresh_info()
        ip, interface, gateway, error = self.net
        wide = self.w >= 70 and self.h >= 22
        split = self.w // 2
        pad = (self.h - 22) // 3 if wide else 0
        y = 4 + pad
        status = agent.status
        if agent.transfer["active"]:
            status += "   " + transfer_text()
        job = getattr(self, "job", None)
        task = ""
        if job and job["done"]:
            _, _, done = self.job_state()
            total = sum(item["total"] for item in job["items"]) or job["total"]
            task = f"{size_text(done)} из {size_text(total)}" if total else "Идёт операция"
            if job["done"] in agent.replies:
                task = "Операция завершена"
            status = task + "   F5  Подробнее"
        visible = self.ticker(2, 2, status, self.warn if agent.status.startswith("Нет") else self.bright,
                              split - 3 if wide else self.w - 4)
        if hasattr(self.screen, "canvas"):
            self.screen.dashboard = (index, TOOLS, visible, agent.connected.is_set(),
                                     self.net, self.ram, self.drives, task)
        if wide:
            self.put(2, split + 3, "IPv4  " + (ip or "нет адреса"), self.good if ip and not error else self.warn)
            self.put(y, 2, "ИНСТРУМЕНТЫ", self.accent)
            for row in range(y, self.h - 5):
                self.put(row, split, "│", self.accent)
            self.side_panel(y, split + 3, "F4  Журнал сеанса")
            y += 1
        else:
            self.put(3, 2, ip or error, self.accent)
        capacity = max(1, self.h - y - 4)
        offset = 0 if wide else max(0, index - capacity + 1)
        # На низком экране пункты идут без промежутков между группами: иначе последний не поместится.
        gaps = wide and y + len(TOOLS) + len(SEPARATED) <= self.h - 4
        for i, (name, _) in enumerate(TOOLS):
            row = y + i - offset + (sum(i >= s for s in SEPARATED) if gaps else 0)
            if row < y or row >= self.h - 4:
                continue
            width = (split if wide else self.w) - 4
            label = f" {TOOL_KEYS[i]}   {name}"
            self.put(row, 2, label.ljust(width), self.title if i == index else 0, width)
            self.hit(row, 2, width, i)
        self.put(self.h - 4, 1, "─" * (self.w - 2), self.accent)
        for i, line in enumerate(textwrap.wrap(TOOLS[index][1], max(1, self.w - 4))[:2]):
            self.put(self.h - 3 + i, 2, line, self.warn if index >= TOOL_REBOOT else self.bright)
        footer = "  ↑ ↓  Выбор    Enter  Открыть    F2  Сеть    F4  Журнал"
        if task:
            footer += "    F5  Ход"
        if preview_theme:
            footer = "  ←  Пред.    →  След.    1-9, 0    Enter  Применить    Esc  Отмена"
        elif hasattr(self.screen, "canvas"):
            if task:
                footer = "  ↑ ↓  Выбор    Enter    F2  Сеть    F4  Журнал    F5  Ход"
            footer += "    F6  Тема"
        self.put(self.h - 1, 0, footer.ljust(self.w), self.bar)

    def choose_theme(self, index: int) -> None:
        """Примерка на текущем меню. Тема действует до выхода из Recovery."""
        from themes import THEMES

        canvas = self.screen.canvas
        original = canvas.theme
        n = THEMES.index(original)
        while True:
            canvas.theme = THEMES[n]
            self.header(f"Тема {n + 1} из {len(THEMES)}   {canvas.theme.name}")
            self.dashboard(index, preview_theme=True)
            key = self.read_key()
            if key in BACK_KEYS:
                canvas.theme = original
                return
            if key in (10, 13, curses.KEY_ENTER):
                return
            if key in (curses.KEY_LEFT, curses.KEY_UP, curses.KEY_PPAGE):
                n = (n - 1) % len(THEMES)
            elif key in (curses.KEY_RIGHT, curses.KEY_DOWN, curses.KEY_NPAGE):
                n = (n + 1) % len(THEMES)
            elif ord("0") <= key <= ord("9"):
                n = (key - ord("1")) % 10

    def side_panel(self, y: int, x: int, tip: str) -> None:
        """Общие сведения справа: сеть, свободная память и накопители."""
        _, interface, gateway, error = self.net
        self.put(y, x, "СЕТЬ", self.accent)
        self.put(y + 1, x, interface or "Ethernet не найден", self.bright)
        self.put(y + 2, x, "Шлюз  " + (gateway or "нет"))
        self.ticker(y + 3, x, error or tip, self.warn if error or tip.startswith("Нет") else 0, self.w - x - 1)
        self.put(y + 5, x, "СВОБОДНО ОЗУ", self.accent)
        self.put(y + 6, x, self.ram)
        self.put(y + 8, x, f"НАКОПИТЕЛИ   {len(self.drives)}", self.accent)
        slots = self.h - 14 - y
        for i, label in enumerate(self.drives[:slots]):
            if i == slots - 1 and len(self.drives) > slots:
                label = f"Ещё {len(self.drives)-i} в разделе «Диски»"
            self.put(y + 9 + i, x, label)
        if not self.drives:
            self.put(y + 9, x, "Диски не обнаружены", self.warn)

    def operator_view(self) -> int:
        """Recovery, загруженный оператором: только общие сведения и журнал операций.

        Возвращает 0 - журнал целиком, 1 - переход в обычный режим, 2 - перезагрузка."""
        while True:
            self.screen.timeout(1000)
            self.header("Сеанс оператора")
            self.refresh_info()
            ip, _, _, error = self.net
            wide = self.w >= 70 and self.h >= 22
            split = self.w // 2 if wide else self.w
            status = agent.status
            if agent.transfer["active"]:
                status += "   " + transfer_text()
            self.ticker(2, 2, status, self.warn if agent.status.startswith("Нет") else self.bright,
                        split - 3 if wide else self.w - 4)
            if wide:
                self.put(2, split + 3, "IPv4  " + (ip or "нет адреса"), self.good if ip and not error else self.warn)
                for row in range(4, self.h - 3):
                    self.put(row, split, "│", self.accent)
                self.side_panel(4, split + 3, "Управляет оператор")
                top = 4
            else:
                self.put(3, 2, ip or error, self.accent)
                top = 5
            width = split - 4
            self.put(top, 2, "ЖУРНАЛ ОПЕРАЦИЙ", self.accent)
            rows = max(0, self.h - 3 - top - 1)
            lines = journal_rows(agent.journal, width, rows) or ["Пусто"]
            for i, line in enumerate(lines):
                self.put(top + 1 + i, 2, line, 0, width)
            self.put(self.h - 2, 2, "Компьютером управляет оператор. Локальные инструменты - F9.", self.warn)
            self.put(self.h - 1, 0, "  F4  Журнал целиком    F9  Обычный режим    F10  Перезагрузка".ljust(self.w), self.bar)
            key = self.read_key()
            if key in (curses.KEY_F4, 10, 13, curses.KEY_ENTER):
                return 0
            if key == curses.KEY_F9:
                return 1
            if key == curses.KEY_F10:
                return 2

    def job_view(self) -> int:
        """Задание DNO Recovery: шаги с состояниями, текущий шаг и журнал.

        Возвращает 0 - журнал целиком, 1 - переход в обычный режим, 2 - перезагрузка (1 и 2 - только когда
        задание не выполняется)."""
        import job_runner

        marks = {"pending": "·", "running": "▶", "done": "✓", "failed": "✗"}
        while True:
            self.screen.timeout(1000)
            job = job_runner.public()
            running = job.get("state") in ("checking", "running", None)
            self.header("Задание")
            self.refresh_info()
            ip, _, _, error = self.net
            wide = self.w >= 70 and self.h >= 22
            split = self.w // 2 if wide else self.w
            title = {"checking": "Проверка разметки перед заданием", "running": "Выполняется задание",
                     "done": "Задание выполнено, возврат в систему", "failed": "Задание не выполнено"}.get(
                job.get("state"), "Подготовка задания")
            self.put(2, 2, title, self.warn if job.get("state") == "failed" else self.good if job.get("state") == "done"
                     else self.bright, split - 3 if wide else self.w - 4)
            if wide:
                self.put(2, split + 3, "IPv4  " + (ip or "нет адреса"), self.good if ip and not error else self.warn)
                for row in range(4, self.h - 3):
                    self.put(row, split, "│", self.accent)
                self.side_panel(4, split + 3, agent.status)
            width = split - 4
            row = 4
            self.put(row, 2, "ШАГИ", self.accent)
            row += 1
            texts = (agent.profile.get("job") or {}).get("texts") or []
            steps = job.get("steps") or []
            room = max(3, (self.h - 3 - row) // 2)
            current = max(0, job.get("step", 0) or 0)
            first = max(0, min(current - room // 2, len(texts) - room))
            for number in range(first, min(len(texts), first + room)):
                mark = steps[number][0] if number < len(steps) else "pending"
                style = self.warn if mark == "failed" else self.good if mark == "done" else \
                    self.bright if mark == "running" else 0
                self.put(row, 2, f"{marks.get(mark, '·')} {number + 1}. {texts[number]}", style, width)
                row += 1
            if job.get("error"):
                for line in textwrap.wrap(job["error"], max(10, width))[:3]:
                    self.put(row, 2, line, self.warn, width)
                    row += 1
            row += 1
            self.put(row, 2, "ЖУРНАЛ", self.accent)
            for i, line in enumerate(journal_rows(agent.journal, width, self.h - 4 - row)):
                self.put(row + 1 + i, 2, line, 0, width)
            if running:
                self.put(self.h - 2, 2, "Не выключайте компьютер: идёт изменение дисков.", self.warn)
                keys = "  F4  Журнал целиком"
            elif job.get("state") == "failed":
                self.put(self.h - 2, 2, "Recovery ждёт оператора. Локальные инструменты - F9.", self.warn)
                keys = "  F4  Журнал целиком    F9  Обычный режим    F10  Перезагрузка"
            else:
                keys = "  F4  Журнал целиком"
            self.put(self.h - 1, 0, keys.ljust(self.w), self.bar)
            key = self.read_key()
            if key in (curses.KEY_F4, 10, 13, curses.KEY_ENTER):
                return 0
            if key == curses.KEY_F9 and job.get("state") == "failed":
                return 1
            if key == curses.KEY_F10 and job.get("state") == "failed":
                return 2

    def journal_view(self, section: str = "") -> None:
        """Журнал сеанса целиком (journal.history, не только последние строки экрана): новые записи сверху,
        длинные строки переносятся по ширине экрана. ↑ ↓ - строка, PgUp / PgDn - страница, Home / End -
        начало и конец; Esc, Backspace, Enter, F4 - назад. Пока журнал листают, новые записи не сдвигают вид."""
        offset = 0
        total = 0
        wrapped: dict[int, list[str]] = {}
        width = 0
        while True:
            self.screen.timeout(1000)
            self.header(section or TOOLS[TOOL_JOURNAL][0])
            if width != self.w - 4:
                width, wrapped = self.w - 4, {}
            lines, end, _ = journal.since(0)
            first = end - len(lines)
            for number in [n for n in wrapped if n < first]:
                del wrapped[number]
            body: list[str] = []
            for number in range(end - 1, first - 1, -1):
                rows = wrapped.get(number)
                if rows is None:
                    rows = wrapped[number] = wrap_entry(JOURNAL_DATE.sub("", lines[number - first], count=1), width)
                body += rows
            if offset and total:
                offset += max(0, len(body) - total)
            total = len(body)
            self.put(2, 2, f"Записей в сеансе: {len(lines)}. Новые сверху.", self.accent)
            top = 4
            capacity = max(1, self.h - top - 3)
            offset = min(max(0, offset), max(0, len(body) - capacity))
            for i, row in enumerate(body[offset:offset + capacity]):
                self.put(top + i, 2, row, 0, width)
            if not body:
                self.put(top, 2, "Пусто", self.warn)
            elif len(body) > capacity:
                self.put(self.h - 2, 2, f"Строки {offset + 1}-{min(len(body), offset + capacity)} из {len(body)}",
                         self.bright)
            self.put(self.h - 1, 0, "  ↑ ↓  Строка    PgUp / PgDn  Страница    Home / End    Esc/Backspace  Назад"
                     .ljust(self.w), self.bar)
            key = self.read_key()
            if key in BACK_KEYS or key in (10, 13, curses.KEY_ENTER, curses.KEY_F4):
                return
            if key in (curses.KEY_UP, curses.KEY_DOWN):
                offset += 1 if key == curses.KEY_DOWN else -1
            elif key in (curses.KEY_PPAGE, curses.KEY_NPAGE):
                offset += capacity if key == curses.KEY_NPAGE else -capacity
            elif key == curses.KEY_HOME:
                offset = 0
            elif key == curses.KEY_END:
                offset = len(body)
            offset = min(max(0, offset), max(0, len(body) - capacity))

    def choose(self, title: str, options: list[str], main: bool = False, section: str = "", start: int = 0,
               preview: Any = None, preview_rows: int = 0) -> int:
        """Список с выбором. preview(index, row, width) рисует пояснение выбранной строки в preview_rows
        строках под списком."""
        index = self.selection if main else min(max(0, start), max(0, len(options) - 1))
        while True:
            self.screen.timeout(1000)
            self.header("Обслуживание" if main else section or TOOLS[self.selection][0])
            lines = textwrap.wrap(clean(title), max(1, self.w - 5))
            start = 3 + min(3, len(lines))
            rows = preview_rows if preview is not None and self.h - start - 3 - preview_rows >= 3 else 0
            capacity = max(1, self.h - start - 3 - rows)
            if main:
                self.dashboard(index)
            else:
                for i, line in enumerate(lines[:3]):
                    self.put(2 + i, 2, line, self.warn if title == "Ошибка" else self.accent)
                offset = max(0, index - capacity + 1)
                for i, item in enumerate(options[offset:offset + capacity], offset):
                    label = f" {i + 1:2}  {item}"
                    self.put(start + i - offset, 2, label.ljust(self.w - 4), self.title if i == index else 0, self.w - 4)
                    self.hit(start + i - offset, 2, self.w - 4, i)
                if options:
                    details = clean(options[index])
                    if len(options[index]) <= self.w - 9:
                        details = f"Выбрано   {index + 1} из {len(options)}"
                    self.put(self.h - 2, 2, details, self.bright)
                    if rows:
                        preview(index, self.h - 2 - rows, self.w - 4)
                else:
                    self.put(start, 2, "Нет доступных записей. Нажмите Esc.", self.warn)
                self.put(self.h - 1, 0, "  ↑ ↓  Выбор    Enter  Открыть    Esc/Backspace  Назад    PgUp / PgDn".ljust(self.w), self.bar)
            key = self.read_key()
            if key in BACK_KEYS and not main:
                return -1
            if main and key == curses.KEY_F6 and hasattr(self.screen, "canvas"):
                self.choose_theme(index)
                continue
            if CLICK <= key < CLICK + len(options):
                index, key = key - CLICK, 10
            if main and key == curses.KEY_F5 and getattr(self, "job", None) and self.job["done"]:
                index, key = TOOL_IMAGES, 10
            if main and key in (curses.KEY_F2, curses.KEY_F4):
                index = {curses.KEY_F2: TOOL_NETWORK, curses.KEY_F4: TOOL_JOURNAL}[key]
                key = 10
            if key in (10, 13, curses.KEY_ENTER) and options:
                if main:
                    self.selection = index
                return index
            if main and 0 < key < 128 and chr(key) in TOOL_KEYS[:len(options)]:
                index = TOOL_KEYS.index(chr(key))
            if options and key in (curses.KEY_UP, curses.KEY_DOWN):
                index = (index + (1 if key == curses.KEY_DOWN else -1)) % len(options)
            if options and key in (curses.KEY_PPAGE, curses.KEY_NPAGE):
                index = min(len(options) - 1, max(0, index + (capacity if key == curses.KEY_NPAGE else -capacity)))

    def checklist(self, title: str, options: list[str], checked: list[bool], section: str = "",
                  empty: str = "Отметьте хотя бы один пункт") -> list[int] | None:
        """Список с отметками: Пробел отмечает пункт, Enter - дальше с отмеченными (номера по порядку).

        Esc - None. Без отметок Enter не проходит, внизу - пояснение empty."""
        marks = [bool(m) for m in checked] + [False] * max(0, len(options) - len(checked))
        index = 0
        error = ""
        self.screen.timeout(1000)
        while True:
            self.header(section or TOOLS[self.selection][0])
            lines = textwrap.wrap(clean(title), max(1, self.w - 5))
            for i, line in enumerate(lines[:3]):
                self.put(2 + i, 2, line, self.accent)
            start = 3 + min(3, len(lines))
            capacity = max(1, self.h - start - 3)
            offset = max(0, index - capacity + 1)
            for i, item in enumerate(options[offset:offset + capacity], offset):
                label = f" [{'x' if marks[i] else ' '}]  {item}"
                self.put(start + i - offset, 2, label.ljust(self.w - 4), self.title if i == index else 0, self.w - 4)
                self.hit(start + i - offset, 2, self.w - 4, i)
            count = sum(marks)
            self.put(self.h - 2, 2, error or f"Отмечено {count} из {len(options)}", self.warn if error else self.bright)
            self.put(self.h - 1, 0, "  Пробел  Отметить    Enter  Далее    Esc/Backspace  Назад".ljust(self.w), self.bar)
            key = self.read_key()
            if CLICK <= key < CLICK + len(options):
                index, key = key - CLICK, 32
            if key in BACK_KEYS:
                return None
            if key in (10, 13, curses.KEY_ENTER):
                if any(marks):
                    return [i for i, mark in enumerate(marks) if mark]
                error = empty
                continue
            error = ""
            if options and key in (32, curses.KEY_IC):
                marks[index] = not marks[index]
            elif options and key in (curses.KEY_UP, curses.KEY_DOWN):
                index = (index + (1 if key == curses.KEY_DOWN else -1)) % len(options)
            elif options and key in (curses.KEY_PPAGE, curses.KEY_NPAGE):
                index = min(len(options) - 1, max(0, index + (capacity if key == curses.KEY_NPAGE else -capacity)))

    def tree_checklist(self, title: str, groups: list[tuple[str, list[dict[str, Any]]]], section: str = "",
                       total: Any = None, marked: set[tuple[int, int]] | None = None,
                       empty: str = "Отметьте диск или раздел (Пробел)") -> set[tuple[int, int]] | None:
        """Дерево с отметками: заголовок группы (диск) и её строки (разделы).

        Строка - {text, enabled, reason}. Пробел на диске отмечает или снимает все его доступные разделы,
        на разделе - только его; Enter - дальше, Esc - None. Возвращает пары (номер группы, номер строки);
        total(отмеченные) - подпись внизу, marked - отметки при показе, empty - пояснение, когда ничего не отмечено."""
        rows: list[tuple[int, int]] = []
        for g, (_, items) in enumerate(groups):
            rows.append((g, -1))
            rows += [(g, i) for i in range(len(items))]
        marked = set(marked or ())
        index, error = 0, ""
        self.screen.timeout(1000)
        while True:
            self.header(section or TOOLS[self.selection][0])
            lines = textwrap.wrap(clean(title), max(1, self.w - 5))
            for i, line in enumerate(lines[:3]):
                self.put(2 + i, 2, line, self.accent)
            top = 3 + len(lines[:3])
            capacity = max(1, self.h - top - 4)
            offset = max(0, index - capacity + 1)
            for position, (g, i) in enumerate(rows[offset:offset + capacity], offset):
                head, items = groups[g]
                if i < 0:
                    usable = {(g, n) for n, item in enumerate(items) if item["enabled"]}
                    mark = "x" if usable and usable <= marked else "-" if usable & marked else " " if usable else "!"
                    label, style = f" [{mark}]  {head}", self.accent
                else:
                    item = items[i]
                    mark = ("x" if (g, i) in marked else " ") if item["enabled"] else "!"
                    branch = "└─" if i == len(items) - 1 else "├─"
                    label, style = f"  {branch} [{mark}]  {item['text']}", 0
                width = self.w - 4
                self.put(top + position - offset, 2, label.ljust(width), self.title if position == index else style, width)
                self.hit(top + position - offset, 2, width, position)
            g, i = rows[index]
            note = error
            if not note and i >= 0 and not groups[g][1][i]["enabled"]:
                note = "Недоступно: " + (groups[g][1][i]["reason"] or "раздел нельзя прочитать")
            if not note:
                note = total(marked) if total else f"Отмечено: {len(marked)}"
            self.put(self.h - 2, 2, note, self.warn if error or note.startswith("Недоступно") else self.bright)
            self.put(self.h - 1, 0, "  Пробел  Отметить    Enter  Далее    Esc/Backspace  Назад".ljust(self.w), self.bar)
            key = self.read_key()
            if CLICK <= key < CLICK + len(rows):
                index, key = key - CLICK, 32
                g, i = rows[index]
            if key in BACK_KEYS:
                return None
            if key in (10, 13, curses.KEY_ENTER):
                if marked:
                    return marked
                error = empty
                continue
            error = ""
            if key in (32, curses.KEY_IC):
                usable = {(g, n) for n, item in enumerate(groups[g][1]) if item["enabled"]}
                chosen = usable if i < 0 else usable & {(g, i)}
                if not chosen:
                    # У недоступной строки внизу остаётся её причина.
                    error = "Здесь нечего отметить" if i < 0 else ""
                elif chosen <= marked:
                    marked -= chosen
                else:
                    marked |= chosen
            elif key in (curses.KEY_UP, curses.KEY_DOWN):
                index = (index + (1 if key == curses.KEY_DOWN else -1)) % len(rows)
            elif key in (curses.KEY_PPAGE, curses.KEY_NPAGE):
                index = min(len(rows) - 1, max(0, index + (capacity if key == curses.KEY_NPAGE else -capacity)))

    def dialog(self, title: str, lines: list[str] | tuple[str, ...], buttons: tuple[str, ...] = ("OK",),
               default: int = 0, section: str = "", pinned: str = "", preview: Any = None) -> int:
        """Сообщение с кнопками внизу: текст не выбирается, ← → (↑ ↓, Tab) выбирают кнопку, Enter нажимает её.

        Esc - ответ -1. Длинный текст листается PgUp / PgDn, строки «Внимание...» выделены."""
        index = min(max(0, default), len(buttons) - 1)
        offset = 0
        self.screen.timeout(1000)
        while True:
            self.header(section or TOOLS[self.selection][0])
            head = textwrap.wrap(clean(title), max(1, self.w - 5))[:3]
            for i, line in enumerate(head):
                self.put(2 + i, 2, line, self.warn if title.startswith("Ошибка") else self.accent)
            body: list[tuple[str, int]] = []
            for line in lines:
                style = self.warn if str(line).startswith("Внимание") else 0
                body += [(part, style) for part in textwrap.wrap(str(line), max(1, self.w - 6))] or [("", 0)]
            top = 3 + len(head)
            if pinned:
                summary = textwrap.wrap(clean(pinned), max(1, self.w - 5))
                if len(summary) > 3:
                    summary = [summary[0], summary[1], "Полный список изменений ниже"]
                for part in summary:
                    self.put(top, 2, part, self.warn)
                    top += 1
                top += 1
            if preview and self.h - top >= 14:
                preview(top, self.w - 4)
                top += 3
            capacity = max(1, self.h - top - 5)
            offset = min(offset, max(0, len(body) - capacity))
            for i, (line, style) in enumerate(body[offset:offset + capacity]):
                self.put(top + i, 3, line, style)
            if len(body) > capacity:
                self.put(self.h - 4, 3, f"Строки {offset + 1}-{min(len(body), offset + capacity)} из {len(body)},"
                                        " PgUp / PgDn - листать", self.accent)
            x = 2
            for i, text in enumerate(buttons):
                label = f"[ {text} ]"
                self.put(self.h - 3, x, label, self.title if i == index else self.bright)
                self.hit(self.h - 3, x, len(label), i)
                x += len(label) + 3
            self.put(self.h - 1, 0, "  ← →  Кнопка    Enter  Выбрать    Esc/Backspace  Назад".ljust(self.w), self.bar)
            key = self.read_key()
            if CLICK <= key < CLICK + len(buttons):
                return key - CLICK
            if key in BACK_KEYS:
                return -1
            if key in (10, 13, curses.KEY_ENTER):
                return index
            if key in (curses.KEY_LEFT, curses.KEY_UP, curses.KEY_BTAB):
                index = (index - 1) % len(buttons)
            elif key in (curses.KEY_RIGHT, curses.KEY_DOWN, 9):
                index = (index + 1) % len(buttons)
            elif key in (curses.KEY_PPAGE, curses.KEY_NPAGE):
                offset = max(0, offset + (capacity if key == curses.KEY_NPAGE else -capacity))

    def ask(self, title: str, hints: tuple[str, ...] = (), error: str = "", initial: str = "",
            secret: bool = False) -> str:
        """Строка ввода; secret - пароль: вместо символов звёздочки, пробелы по краям не обрезаются."""
        value = initial
        self.screen.timeout(-1)
        while True:
            self.header("Вход в консоль" if secret else "Подключение к серверу" if hints else "Ввод параметров")
            row = 2
            for n, hint in enumerate(hints):
                for part in textwrap.wrap(hint, max(1, self.w - 4)):
                    self.put(row, 2, part, self.title if n == 1 else 0)
                    row += 1
            row = min(row + 1, self.h - 7)
            self.put(row, 2, title, self.bright)
            width = max(1, self.w - 5)
            shown = "*" * len(value) if secret else value
            self.put(row + 2, 2, (shown[-width:] + "_").ljust(width + 1), self.title)
            self.put(row + 4, 2, error, self.warn)
            self.put(self.h - 1, 0, "  Enter  Продолжить    Esc  Отмена    Ctrl+U  Очистить".ljust(self.w), self.bar)
            key = self.read_key(self.screen.get_wch)
            if key == "\x1b":
                raise Back
            if key in ("\n", "\r", curses.KEY_ENTER):
                return value if secret else value.strip()
            if key in ("\b", "\x7f", curses.KEY_BACKSPACE):
                value = value[:-1]
            elif key == "\x15":
                value = ""
            elif isinstance(key, str) and key.isprintable() and len(value) < 200:
                value += key
