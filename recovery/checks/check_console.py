"""Проверка меню в собранном initramfs без записи на блочные устройства."""

import curses
import io
import json
from unittest.mock import patch

import menu
import boot_menu
import disk_menu
import grub_menu
import image_menu
from console import Back, TOOL_CLEANUP, TOOL_GRUB, TOOL_JOURNAL, TOOL_KEYS, TOOL_NETWORK, TOOLS
import screen as rfb
from diagnostics import smart_summary


class Screen:
    def __init__(self, width, height, keys=()):
        self.width = width
        self.height = height
        self.keys = iter(keys)

    def getmaxyx(self):
        return self.height, self.width

    def erase(self):
        self.rows = [" " * self.width for _ in range(self.height)]

    def addstr(self, y, x, text, style):
        assert 0 <= y < self.height and 0 <= x <= self.width - len(text)
        row = self.rows[y]
        self.rows[y] = row[:x] + text + row[x + len(text):]

    def getch(self):
        return next(self.keys)

    get_wch = getch

    def keypad(self, flag):
        pass

    def timeout(self, delay):
        pass

    def refresh(self):
        pass


def console(width, height, keys=()):
    with patch.object(curses, "has_colors", return_value=False):
        ui = menu.Menu(Screen(width, height, keys))
    ui.profile = dict(peer="10.1.2.3", port=443, public_key_cert="test")
    ui.next_refresh = float("inf")
    ui.net = ("192.168.1.103/24", "eth0  Статический IPv4", "192.168.1.1", "")
    return ui


for w, h in ((60, 20), (72, 22), (80, 25), (106, 33), (160, 50)):
    for i, (name, _) in enumerate(TOOLS):
        ui = console(w, h, [ord(TOOL_KEYS[i]), 10])
        assert ui.choose("Меню", list(TOOLS), True) == i
        page = "\n".join(ui.screen.rows)
        assert name in page and "192.168.1.103" in page
        if w >= 72:
            assert "192.168.1.1" in page and "Статический IPv4" in page

for key, index in ((curses.KEY_F2, TOOL_NETWORK), (curses.KEY_F4, TOOL_JOURNAL)):
    assert console(80, 25, [key]).choose("Меню", list(TOOLS), True) == index

for back in (8, 127, curses.KEY_BACKSPACE, rfb.SPECIAL[0xff08][0]):
    assert console(80, 25, [back]).choose("Меню", ["Пункт"]) == -1
    assert console(80, 25, [back]).dialog("Проверка", ["Текст"], ("Нет", "Да")) == -1
    assert console(80, 25, [back]).checklist("Меню", ["Пункт"], [True]) is None
    assert console(80, 25, [back]).tree_checklist("Меню", [("Диск", [])]) is None
    assert console(80, 25, ["a", "b", chr(back) if back < 256 else back, "\n"]).ask("Имя") == "a"
    esp = dict(device="/dev/sda1", files=[dict(path=r"\EFI\test\a.efi"), dict(path=r"\EFI\b.efi")])
    assert console(80, 25, [10, curses.KEY_DOWN, 10, back, curses.KEY_UP, 10]).browse_esp(esp) == r"\EFI\b.efi"
    try:
        console(80, 25, [back]).browse_esp(esp)
        raise AssertionError("Backspace в корне EFI")
    except Back:
        pass

for w, h in ((60, 20), (80, 25)):
    ui = console(w, h, [curses.KEY_NPAGE, 10])
    summary = image_menu.restore_summary(["replace:/dev/sda1", "merge:/dev/sda2", "free:/dev/sdb:1"])
    assert ui.dialog("Восстановить?", ["Данные"] * 50, ("Отмена", "Да"), pinned=summary) == 0
    assert "Будут стёрты: /dev/sda1" in "\n".join(ui.screen.rows)

ui = console(80, 25, ["\x1b"])
try:
    ui.ask("Отмена")
    raise AssertionError("Esc не отменил ввод")
except Back:
    pass

# Ручная загрузка с паролем в профиле: Esc не обходит ввод, неверный пароль не открывает консоль,
# символы на экране скрыты. Из сеанса оператора Esc отменяет переход в обычный режим.
import base64
import hashlib

salt = b"0123456789abcdef"
digest = hashlib.scrypt(b"ok", salt=salt, n=2**14, r=8, p=1, dklen=32)
stored = "scrypt$16384$8$1$%s$%s" % (base64.b64encode(salt).decode(), base64.b64encode(digest).decode())
ui = console(80, 25, ["\x1b", "b", "a", "d", "\n", "o", "k", "\n"])
ui.profile["password"] = stored
ui.locked = True
original_put = ui.put
shown = []
ui.put = lambda y, x, text, style=0, limit=None: (shown.append(text), original_put(y, x, text, style, limit))[1]
assert ui.unlock() and not ui.locked
assert not any("ok_" in text or "bad" in text for text in shown) and any("**_" in text for text in shown)
ui = console(80, 25, ["\x1b"])
ui.profile["password"] = stored
assert ui.unlock(cancel=True) is False
assert not menu.host.check_console_password(stored, "") and not menu.host.check_console_password("broken", "ok")

# Консоль сама набирает ядро по профилю и рядом принимает прямое подключение (F3 больше нет).
with patch.object(menu.agent, "start") as start:
    ui = console(80, 25)
    ui.start_workers(ui.profile)
    assert start.call_count == 2
    assert start.call_args_list[0].args[0] == dict(ui.profile, persistent=True)
    assert start.call_args_list[1].args[0] == dict(ui.profile, listen=True, quiet=True)
assert not hasattr(menu.Menu, "pair")
# Вход оператора и задание тоже набирают ядро сами (рядом приём прямого подключения): ядро не хранит
# сеансы, после его перезапуска сеанс возвращается только набором. Правило простоя - у входа и задания.
with patch.object(menu.agent, "start") as start, patch.object(menu.threading, "Thread") as thread:
    for boot, automatic, operator, job in (("operator", True, True, False), ("job", True, False, True),
                                           ("manual", False, False, False)):
        start.reset_mock()
        ui = console(80, 25)
        cfg = dict(ui.profile, peer="192.0.2.1", port=8810, boot=boot, automatic=automatic)
        ui.connect_core(cfg)
        assert (ui.operator, ui.job_mode) == (operator, job), boot
        assert start.call_count == 2 and start.call_args_list[0].args == (dict(cfg, persistent=True), automatic)
        assert start.call_args_list[1].args[0] == dict(cfg, listen=True, quiet=True)
        assert (thread.call_args is not None and thread.call_args.kwargs.get("target") == ui.run_job) == job
        thread.reset_mock()
# Связь есть, пока на связи хотя бы один из двух каналов.
menu.agent.channel_state(True)
menu.agent.channel_state(True)
menu.agent.channel_state(False)
assert menu.agent.connected.is_set()
menu.agent.channel_state(False)
assert not menu.agent.connected.is_set()
assert console(80, 25, [curses.KEY_F3, curses.KEY_F4]).choose("Меню", list(TOOLS), True) == TOOL_JOURNAL

# Обзор папок раздела: Enter - в папку, «..» - выше, Esc в корне - отмена.
import tempfile
from pathlib import Path

with tempfile.TemporaryDirectory() as top, patch.object(menu.host, "run"):
    root = Path(top)
    target = root / "report.txt"
    disk_menu.copy_new(io.BytesIO(b"abc"), target, 3)
    try:
        disk_menu.copy_new(io.BytesIO(b"new"), target, 3)
        raise AssertionError("Существующий файл заменён")
    except FileExistsError:
        assert target.read_bytes() == b"abc"
    partial = root / "partial"
    try:
        disk_menu.copy_new(io.BytesIO(b"x"), partial, 3)
        raise AssertionError("Не обнаружена неполная запись")
    except OSError:
        assert not partial.exists()
    (root / "iso" / "sub").mkdir(parents=True)
    (root / "iso" / "mos.iso").write_bytes(b"0" * 4096)
    (root / "readme.txt").write_text("x")
    with patch.object(disk_menu, "BROWSE_ROOT", root):
        for back in (8, 127, curses.KEY_BACKSPACE):
            ui = console(80, 25, [10, curses.KEY_DOWN, 10, back, curses.KEY_UP, 10])
            assert ui.browse("/dev/sdb1", ".iso") == "iso/mos.iso"
        ui = console(80, 25, [10, 10, 10, curses.KEY_DOWN, curses.KEY_DOWN, 10])
        assert ui.browse("/dev/sdb1", ".iso") == "iso/mos.iso"
        try:
            console(80, 25, [27]).browse("/dev/sdb1", ".iso")
            raise AssertionError("Esc в корне не отменил выбор")
        except Back:
            pass

nodes = [dict(path="/dev/sr0", type="rom", fstype="iso9660", label="MOS", size=4 << 30),
         dict(path="/dev/sdb1", type="part", fstype="vfat", label="USB", size=32 << 30),
         dict(path="/dev/sdb2", type="part", fstype="ntfs", label="WIN", size=32 << 30)]
assert "неизвестно" in smart_summary("", 2)[0]
assert "проблеме" in smart_summary('{"smart_status":{"passed":false}}', 8)[0]
summary = smart_summary(json.dumps(dict(smart_status=dict(passed=True), temperature=dict(current=42),
                                        nvme_smart_health_information_log=dict(percentage_used=0))), 0)
assert "Температура: 42 °C" in summary and "Израсходовано ресурса NVMe: 0%" in summary
with tempfile.TemporaryDirectory() as top, patch.object(disk_menu, "EXPORT_ROOT", Path(top)), \
        patch.object(menu.host, "lsblk_nodes", return_value=[dict(nodes[1], parent="/dev/sdb")]), \
        patch.object(menu.host, "device_busy", return_value=""), patch.object(disk_menu, "usb_target", return_value=True), \
        patch.object(menu.host, "run") as run:
    console(80, 25, [10, 10]).export_usb(io.BytesIO(b"data"), "test.txt", 4)
    assert not run.called
    console(80, 25, [10, curses.KEY_RIGHT, 10, 10]).export_usb(io.BytesIO(b"data"), "test.txt", 4)
    assert (Path(top) / "test.txt").read_bytes() == b"data"
    assert [call.args[0][0] for call in run.call_args_list] == ["mount", "umount"]
with patch.object(menu.host, "lsblk_nodes", return_value=nodes), \
        patch.object(menu.host, "device_busy", return_value=""):
    assert console(80, 25, [10]).iso_source() == ("/dev/sr0", "")
    with patch.object(menu.Menu, "browse", return_value="iso/mos.iso") as browse:
        assert console(80, 25, [curses.KEY_DOWN, 10]).iso_source() == ("/dev/sdb1", "iso/mos.iso")
        browse.assert_called_once_with("/dev/sdb1", ".iso")
    assert console(80, 25, [curses.KEY_DOWN, curses.KEY_DOWN, 10]).iso_source() == ("/dev/sr0", "")

# Восстановление из хранилища сервера: образ, раздел, вариант, подтверждение, итог ядра.
part = dict(key="sda2", path="/dev/sda2", fstype="ext4", label="home", mount="/home", size=4 << 30)
answers = {
    "catalog": dict(id="c", directory="/data/images", items=[dict(image="pc1.dnoimg", name="pc1", created="",
                                                                  host="pc1", own=True, bytes=1 << 20,
                                                                  partitions=[part])]),
    "plan": dict(id="p", choices=[dict(value="free:/dev/vda:1", text="Свободное место", enabled=False,
                                       reason="Мало места"),
                                  dict(value="replace:/dev/vda2", text="Заменить /dev/vda2", enabled=True,
                                       reason="")],
                 choice="replace:/dev/vda2", active=True, plan_hash="h", warnings=["Раздел заменяется"], mount="/home"),
    "restore": dict(id="r", accepted=True, total=1 << 20),
}
calls = []


def ask(kind, data, **_kwargs):
    calls.append((kind, data))
    answer = answers[kind]
    return answer(data) if callable(answer) else answer


GIB_ = 1 << 30
local = [dict(path="/dev/vda", size=100 * GIB_, model="QEMU", free=[dict(start=1, size=10 * GIB_)], partitions=[
    dict(key="/dev/vda1", path="/dev/vda1", fstype="vfat", label="EFI", start=1 << 20, size=512 << 20,
         used=30 << 20, available=True, swap=False, reason="", extended=False),
    dict(key="/dev/vda2", path="/dev/vda2", fstype="ext4", label="", start=20 * GIB_, size=40 * GIB_,
         used=GIB_, available=True, swap=False, reason="", extended=False),
    dict(key="/dev/vda3", path="/dev/vda3", fstype="swap", label="", start=60 * GIB_, size=GIB_,
         used=None, available=False, swap=True, reason="Раздел подкачки", extended=False),
    dict(key="/dev/vda4", path="/dev/vda4", fstype="crypto_LUKS", label="", start=61 * GIB_, size=GIB_,
         used=None, available=False, swap=False, reason="Шифрованный раздел", extended=False)])]

with patch.object(menu.agent, "ask_core", side_effect=ask), \
        patch.object(image_menu.host, "inspect", return_value=dict(disks=local)):
    # Без связи с ядром - пояснение вместо запроса, Esc - назад.
    menu.agent.connected.clear()
    ui = console(80, 25, [27])
    ui.restore()
    assert not calls and "Нет связи с сервером" in "\n".join(ui.screen.rows)
    menu.agent.connected.set()
    menu.agent.replies["r:done"] = dict(id="r:done", done=True, ok=True, warnings=[])
    # Один раздел в образе выбирается сам; курсор стоит на рекомендуемом варианте.
    # Недоступный вариант: окно причины, затем выбор доступного; подтверждение - кнопка «Восстановить».
    ui = console(80, 25, [10, curses.KEY_UP, 10, 10, curses.KEY_DOWN, 10, curses.KEY_DOWN, 10, 10])
    ui.restore()
    assert [kind for kind, _ in calls] == ["catalog", "plan", "restore"]
    assert calls[2][1] == dict(image="pc1.dnoimg", key="sda2", choice="replace:/dev/vda2", plan_hash="h")
    assert "r:done" not in menu.agent.replies and ui.job is None
    assert "Восстановление завершено" in "\n".join(ui.screen.rows)
    # Esc на экране хода: восстановление продолжается, пункт меню возвращает к нему, итог - когда придёт.
    calls.clear()
    ui = console(80, 25, [10, 10, curses.KEY_RIGHT, 10, 27])
    ui.restore()
    assert ui.job and ui.job["done"] == "r:done"
    page = "\n".join(ui.screen.rows)
    assert "Подготовка" in page and "home" in page
    menu.agent.replies["r:done"] = dict(id="r:done", done=True, ok=False, error="Сеть оборвалась", warnings=[])
    ui.screen.keys = iter([10])
    ui.job_progress()
    assert ui.job is None and "Сеть оборвалась" in "\n".join(ui.screen.rows)
    # Несколько разделов: отметки (Пробел), план по строкам с выбором места, подтверждение, один запуск.
    efi = dict(key="sda1", path="/dev/sda1", fstype="vfat", label="", mount="/boot/efi", role="efi", size=512 << 20)
    answers["catalog"] = dict(id="c", directory="/data/images", items=[dict(
        image="pc1.dnoimg", name="pc1", created="", host="pc1", own=True, bytes=2 << 20, partitions=[efi, part])])

    def plan_many(data):
        pinned = data.get("choices") or {}
        home = pinned.get("sda2", "free:/dev/vda:1")
        return dict(id="p", active=True, plan_hash="h2", total=2 << 20, rows=[
            dict(key="sda1", choice="replace:/dev/vda1", active=True, warnings=[], reason="", mount="",
                 fs_uuid="AAAA-BBBB", keep_uuid=False, action="replace",
                 choices=[dict(value="replace:/dev/vda1", text="Заменить /dev/vda1", enabled=True, reason="")]),
            dict(key="sda2", choice=home, active=True, warnings=[], reason="", mount="/home", fs_uuid="",
                 keep_uuid=True, action=home.split(":")[0],
                 choices=[dict(value="free:/dev/vda:1", text="Свободное место", enabled=True, reason=""),
                          dict(value="replace:/dev/vda2", text="Заменить /dev/vda2", enabled=True, reason="")])])

    answers["plan"] = plan_many
    calls.clear()
    menu.agent.replies["r:done"] = dict(id="r:done", done=True, ok=True, warnings=[])
    D, U = curses.KEY_DOWN, curses.KEY_UP
    ui = console(80, 25, [10,                     # образ
                          32, D, 32, 10,          # без отметок Enter не проходит
                          32, U, 32, 10,          # отметки снова, оба раздела: план
                          U, 10, D, 10,           # /home: «Заменить /dev/vda2»
                          D, 10,                  # «Восстановить отмеченные разделы»
                          curses.KEY_RIGHT, 10,   # подтверждение
                          10])                    # итог
    ui.restore()
    assert [kind for kind, _ in calls] == ["catalog", "plan", "plan", "plan", "restore"]
    assert calls[1][1] == dict(image="pc1.dnoimg", keys=["sda1", "sda2"], choices={})
    assert calls[2][1]["choices"] == {"sda2": "replace:/dev/vda2"}
    final = {"sda1": "replace:/dev/vda1", "sda2": "replace:/dev/vda2"}
    assert calls[4][1] == dict(image="pc1.dnoimg", keys=["sda1", "sda2"], choices=final, plan_hash="h2")
    assert "Разделы восстановлены" in "\n".join(ui.screen.rows) and ui.job is None
    # Прежняя программа на сервере отвечает на план без строк: восстановление нескольких разделов не начинается.
    answers["plan"] = dict(id="p", choices=[], choice="", active=True, plan_hash="h")
    calls.clear()
    try:
        console(80, 25, [10, 10]).restore()
        raise AssertionError("план без строк принят")
    except ValueError as error:
        assert "обновите её" in str(error)
    assert [kind for kind, _ in calls] == ["catalog", "plan"]
    # Пустое хранилище - пояснение, как создать образ.
    answers["catalog"] = dict(id="c", directory="/data/images", items=[])
    ui = console(80, 25, [10])
    ui.restore()
    assert "Образов пока нет" in "\n".join(ui.screen.rows)
    menu.agent.connected.clear()

# Схема диска и подписи мест назначения.
assert image_menu.choice_label(dict(value="replace:/dev/vda2", text="x"), local) == \
    "Стереть и заменить    vda2  ext4  40,0 ГиБ"
assert image_menu.choice_label(dict(value="free:/dev/vda:1", text="x"), local).startswith("Новый раздел")
assert image_menu.choice_label(dict(value="replace:/dev/zzz", text="Заменить"), local) == "Заменить"
for w, h in ((60, 20), (80, 25), (160, 50)):
    ui = console(w, h, [10])
    assert ui.choose("Куда?", ["a"], preview=lambda n, row, cells: ui.map_preview("replace:/dev/vda2", local)(row, cells),
                     preview_rows=3) == 0
    page = "\n".join(ui.screen.rows)
    assert ">> vda2" in page or w < 80, page
    assert "Диск /dev/vda" in page and "будет удалено" in page or "остальные" in page, page

# Сохранение: дерево дисков, диск целиком, имя, подтверждение, запрос save, ход по разделам, итог.
saved = []


def ask_save(kind, data, **_kwargs):
    saved.append((kind, data))
    menu.agent.operation.update(stage="transfer", finished=[])
    return dict(id="s", accepted=True, total=1 << 30, file="pc.dnoimg")


with patch.object(menu.agent, "ask_core", side_effect=ask_save), \
        patch.object(image_menu.host, "inspect", return_value=dict(disks=local)):
    menu.agent.connected.set()
    D = curses.KEY_DOWN
    # Пробел на диске отмечает все доступные разделы (и подкачку) - диск целиком.
    menu.agent.replies["s:done"] = dict(id="s:done", done=True, ok=True, warnings=[], bytes=1 << 20)
    ui = console(80, 25, [32, 10, "p", "c", "\n", curses.KEY_RIGHT, 10, 10])
    ui.save()
    assert saved[-1] == ("save", dict(disks=["/dev/vda"], keys=[], name="pc")), saved
    assert "Образ сохранён" in "\n".join(ui.screen.rows) and ui.job is None
    # Один раздел; недоступный раздел не отмечается; Esc на ходе оставляет операцию идти.
    saved.clear()
    ui = console(80, 25, [D, D, D, D, 32, 10,          # LUKS не отмечается, Enter без отметок не проходит
                          curses.KEY_UP, curses.KEY_UP, 32, 10, "\n", curses.KEY_RIGHT, 10, 27])
    ui.save()
    assert saved[-1] == ("save", dict(disks=[], keys=["/dev/vda2"], name="")), saved
    page = "\n".join(ui.screen.rows)
    assert ui.job and "Передача" in page and "ожидает" in page, page
    menu.agent.operation.update(key="/dev/vda2")
    menu.agent.transfer.update(active=True, sending=True, part_done=1, part_total=2, done=10)
    assert ui.job_state()[1] == [" 50%"]
    menu.agent.operation["finished"].append("/dev/vda2")
    menu.agent.transfer["active"] = False
    assert ui.job_state()[1] == ["готово"]
    menu.agent.replies["s:done"] = dict(id="s:done", done=True, ok=False, error="Нет места", warnings=[])
    ui.screen.keys = iter([10])
    ui.job_progress()
    assert ui.job is None and "Нет места" in "\n".join(ui.screen.rows)
    menu.agent.connected.clear()

assert image_menu.created_text("2026-12-09T15:03:00+0300") == "09.12.2026 15:03"
assert [image_menu.plural(n, "раздел", "раздела", "разделов") for n in (1, 2, 5, 11, 21, 22)] == [
    "1 раздел", "2 раздела", "5 разделов", "11 разделов", "21 раздел", "22 раздела"]
assert image_menu.image_part_text(part) == "/home, ext4, «home», 4,0 ГиБ (был /dev/sda2)"
assert image_menu.duration_text(3725) == "1 ч 02 мин" and image_menu.duration_text(65) == "1 мин 05 с"

# Окно с кнопками: длинный текст на узком экране, кнопки стрелками, Esc - -1.
for w, h in ((60, 20), (80, 25), (160, 50)):
    ui = console(w, h, [curses.KEY_RIGHT, curses.KEY_NPAGE, 10])
    assert ui.dialog("Заголовок", ["Строка " + "слово " * 30] * 20, ("Нет", "Да")) == 1
    assert "[ Да ]" in "\n".join(ui.screen.rows)
assert console(80, 25, [27]).dialog("Заголовок", ["x"], ("Нет", "Да")) == -1

# Размер в МиБ: неверный ввод - повтор с пояснением, границы.
ui = console(80, 25, list("\x15abc\n\x1550\n\x15300\n"))
assert ui.ask_mib("Размер", 200 * disk_menu.model.MIB, 512 * disk_menu.model.MIB, 100 * disk_menu.model.MIB) == 300 * disk_menu.model.MIB

# Сеанс оператора: только общие сведения и журнал, F4 - журнал, F9 - обычный режим, F10 - перезагрузка.
menu.agent.journal[:] = ["10:00:00 Чтение разметки", "10:00:05 Изменение разделов"]
for w, h in ((60, 20), (80, 25), (160, 50)):
    for key, result in ((curses.KEY_F4, 0), (curses.KEY_F9, 1), (curses.KEY_F10, 2)):
        ui = console(w, h, [key])
        assert ui.operator_view() == result
        page = "\n".join(ui.screen.rows)
        assert "ЖУРНАЛ ОПЕРАЦИЙ" in page and "Изменение разделов" in page and "192.168.1.103" in page
        assert page.index("Изменение разделов") < page.index("Чтение разметки")
        assert all(name not in page for name, _ in TOOLS[:5])
# Длинная строка журнала при сведениях справа переносится по ширине колонки, а не обрезается.
LONG = "10:00:10 Сервер: Изменение разделов: " + "слово " * 30 + "конец"
menu.agent.journal[:] = ["10:00:00 Чтение разметки", LONG]
for w, h in ((60, 20), (80, 25), (160, 50)):
    ui = console(w, h, [curses.KEY_F4])
    assert ui.operator_view() == 0
    page = "\n".join(ui.screen.rows)
    assert "конец" in page and "Чтение разметки" in page, page
    assert page.index("конец") < page.index("Чтение разметки")
ui = console(80, 25, [curses.KEY_F9, curses.KEY_DOWN, 10])
ui.operator = True
ui.operator_screen()
assert not ui.operator
with patch.object(menu.subprocess, "run") as run, patch.object(menu.os, "sync"), \
        patch.object(menu.host, "lease_holder", return_value=""):
    ui = console(80, 25, [curses.KEY_F10, 10])
    ui.operator = True
    ui.operator_screen()
    run.assert_not_called()
    console(80, 25, [curses.KEY_F10, curses.KEY_DOWN, 10]).operator_screen()
    run.assert_called_once_with(["reboot", "-f"], check=True)

# Редактор UEFI: запись выше в порядке, новая запись через обзор папок ESP, применение.
import copy

boot_info = dict(
    supported=True, writable=True, write_reason="", arch="x86_64", order=["0001", "0002"], current="0001", next="",
    timeout=5,
    entries=[dict(num="0001", label="ROSA", active=True, in_order=True, device="/dev/vda1", disk="/dev/vda",
                  file="\\EFI\\rosa\\shimx64.efi", args="", kind="file", attributes=1, path_text="HD/\\EFI\\rosa",
                  args_binary=False),
             dict(num="0002", label="Network", active=True, in_order=True, device="", disk="", file="", args="",
                  kind="other", attributes=1, path_text="PciRoot(0x0)/Pci(0x3,0x0)", args_binary=False)],
    esps=[dict(device="/dev/vda1", disk="/dev/vda", number=1, partuuid="p1", uuid="", label="", fstype="vfat",
               size=512 << 20, esp=True, mountpoints=[], truncated=False, error="",
               files=[dict(path=p, size=4096) for p in ("\\EFI\\BOOT\\BOOTX64.EFI", "\\EFI\\rosa\\shimx64.efi",
                                                         "\\EFI\\rosa\\grubx64.efi", "\\EFI\\tools\\memtest.efi")])])
D = curses.KEY_DOWN
keys = [D, 10, 10, 27,                     # Boot0002: «Выше в порядке загрузки», назад
        D, D, 10,                          # «Добавить запись...»
        D, D, 10,                          # загрузчик: «Обзор папок раздела...»
        10, D, D, D, 10, D, 10,            # EFI/ -> tools/ -> memtest.efi
        "\x15", "M", "T", "\n",            # название
        D, D, D, D, 10,                    # «Применить изменения»
        D, 10, 10,                         # подтверждение, итог
        27]
with patch.object(menu.host, "efi_inspect", side_effect=lambda: copy.deepcopy(boot_info)), \
        patch.object(menu.host, "efi_apply") as apply:
    ui = console(80, 25, keys)
    ui.firmware()
    steps = apply.call_args.args[0]["steps"]
    create = next(s for s in steps if s["do"] == "create")
    assert create["file"] == "\\EFI\\tools\\memtest.efi" and create["label"] == "MT" and create["device"] == "/dev/vda1"
    assert next(s for s in steps if s["do"] == "order")["order"] == ["0002", "0001", create["ref"]]
    assert not [s for s in steps if s["do"] == "delete"]

# Удаление записи и следующая загрузка один раз; выход без применения спрашивает подтверждение.
keys = [10, D, D, D, D, D, D, D, D, D, 10, D, 10,  # Boot0001 -> «Удалить запись» -> «Удалить»
        10, D, D, 10,                                # Boot0002 -> «Загрузить один раз»
        27, 27, D, 10]                             # назад, выход, «Выйти без применения»
with patch.object(menu.host, "efi_inspect", side_effect=lambda: copy.deepcopy(boot_info)), \
        patch.object(menu.host, "efi_apply") as apply:
    ui = console(80, 25, keys)
    ui.firmware()
    apply.assert_not_called()
info = boot_menu.efi.annotate(copy.deepcopy(boot_info))
state = boot_menu.boot_state(info)
state["entries"].pop(0)
state["next"] = "0002"
plan = boot_menu.efi.plan(info, state)
assert [s["do"] for s in plan["steps"]] == ["delete", "order", "next"]
assert "текущая" in boot_menu.entry_text(info, boot_menu.boot_state(info), boot_menu.boot_state(info)["entries"][0])

# Меню GRUB: выбор в главном меню, правки копятся и записываются одним разом, пересборка и копии - с проверкой.
from core.hosts.partitions import grub

GRUB_UUID = "11111111-2222-3333-4444-555555555555"


def grub_cfg(*versions):
    entries = "".join("""menuentry 'Linux %s' $menuentry_id_option 'linux-%s' {
\tsavedefault
\tlinux /boot/vmlinuz-%s root=UUID=%s ro quiet
\tinitrd /boot/initrd-%s.img
}
""" % (v, v, v, GRUB_UUID, v) for v in versions)
    return """### BEGIN /etc/grub.d/00_header ###
if [ "${next_entry}" ] ; then
   set default="${next_entry}"
else
   set default="${saved_entry}"
fi
set timeout_style=menu
set timeout=4
### END /etc/grub.d/00_header ###
### BEGIN /etc/grub.d/10_linux ###
%s### END /etc/grub.d/10_linux ###
""" % entries


grub_root = dict(uuid=GRUB_UUID, fstype="ext4", subvol="", device="/dev/vda2", name="Linux (pc)", own=True, reason="")
grub_info = dict(root=grub_root, boot=[n % v for v in ("1", "2", "3") for n in ("vmlinuz-%s", "initrd-%s.img")],
                 env_writable=True, env_reason="", mkconfig="/usr/sbin/grub2-mkconfig", esp_menu="",
                 copies=[dict(id="0001-20260101-000000", time="2026-01-01 00:00", title="Изменение настроек")],
                 files=dict(cfg=grub_cfg("2", "1"), env=None,
                            defaults='GRUB_DEFAULT=saved\nGRUB_TIMEOUT=4\nGRUB_CMDLINE_LINUX_DEFAULT="quiet"\n'))


def grub_console(keys, size=(80, 25), systems=(grub_root,), generated="", **extra):
    """Меню GRUB с нажатиями keys; ответ - консоль и вызовы записи."""
    value = dict(copy.deepcopy(grub_info), **extra)
    ui = console(*size, keys)
    with patch.object(menu.host, "grub_systems", return_value=dict(systems=list(systems), skipped=["/dev/vdb1 (LUKS)"])), \
            patch.object(menu.host, "grub_read", side_effect=lambda root: copy.deepcopy(value)), \
            patch.object(menu.host, "grub_generate", return_value=dict(text=generated, log=[])), \
            patch.object(menu.host, "grub_copy", return_value=dict(value["files"], cfg=grub_cfg("1"))), \
            patch.object(menu.host, "grub_write") as write:
        ui.grub()
    return ui, write


for size in ((60, 20), (80, 25), (160, 50)):
    ui, write = grub_console([10, D, 10,                            # пункт по умолчанию: второй
                              D, D, 10, *"\x1515\n",                # время ожидания 15
                              D, 10, D, 10, *"nomodeset\n", 27,     # параметр ядра
                              D, D, 10, D, 10, 10,                  # применить, подтвердить, итог
                              27], size)
    (root, files, seen, title), _ = write.call_args
    assert root["uuid"] == GRUB_UUID and seen == grub_info["files"] and set(files) == {"cfg", "env", "defaults"}
    state = grub.state(dict(grub_info, files=files))
    assert (state["default"], state["timeout"], state["params"]) == ("linux-1", 15, ["quiet", "nomodeset"])
assert any("nomodeset" in line for line in menu.agent.journal)
# Отказ в подтверждении и выход без применения ничего не пишут.
ui, write = grub_console([D, 10, D, 10, D, D, D, D, 10, 10, 27, D, 10])
write.assert_not_called()
# Пересборка: то же меню, меню с новым ядром, меню без ядер, неприменённые изменения.
rebuild = [D, D, D, D, D, D, 10]
ui, write = grub_console([*rebuild, 10, 27], generated=grub_info["files"]["cfg"])
write.assert_not_called()
ui, write = grub_console([*rebuild, D, 10, 10, 27], generated=grub_cfg("3", "2"))
assert write.call_args.args[1] == {"cfg": grub_cfg("3", "2")}
ui, write = grub_console([*rebuild, 10, 27], generated="set timeout=4\n")
write.assert_not_called()
ui, write = grub_console([D, 10, D, 10, D, D, D, D, D, 10, 10, 27, D, 10], generated=grub_cfg("3"))
write.assert_not_called()
# Копия: выбор, отличия, запись только отличающихся файлов.
ui, write = grub_console([*rebuild[:-1], D, 10, 10, D, 10, 10, 27])
assert write.call_args.args[1] == {"cfg": grub_cfg("1")}
# Загрузка один раз недоступна: причина, а не запись.
ui, write = grub_console([D, D, D, D, 10, 10, 27], env_writable=False, env_reason="Настройки GRUB на btrfs")
write.assert_not_called()
# Систем нет, у системы двойник, выбор из двух.
for systems, reason in (((), "LUKS"), ((dict(grub_root, reason="Один UUID"),), "Один UUID")):
    try:
        grub_console([], systems=systems)
        raise AssertionError("меню GRUB открылось")
    except ValueError as error:
        assert reason in str(error)
ui, write = grub_console([D, 10, 27], systems=(grub_root, dict(grub_root, name="Другая", device="/dev/vda3")))
# Записи прошивки и меню GRUB - отдельные пункты главного меню.
assert TOOLS[TOOL_GRUB][0] == grub_menu.SECTION
for keys, name in (([ord("4"), 10], "firmware"), ([ord("5"), 10], "grub")):
    ui = console(80, 25, keys)
    with patch.object(menu.agent, "boot_request", return_value={}), patch.object(menu, "serial"), \
            patch.object(menu.host, "lease_holder", return_value=""), \
            patch.object(ui, name, side_effect=SystemExit) as opened:
        try:
            ui.run()
        except SystemExit:
            pass
        opened.assert_called_once_with()

# Уход по команде сервера: консоль в меню, с открытым инструментом (замок дисков у неё) и в поле ввода. Во время
# записи с консоли, операции сервера или чужого замка - отказ, а не перезагрузка потом.
import threading
import time

agent = menu.agent


class Held(Screen):
    """Консоль стоит на вводе, пока не придёт клавиша (release)."""

    def __init__(self):
        super().__init__(80, 25)
        self.waiting, self.release = threading.Event(), threading.Event()

    def getch(self):
        self.waiting.set()
        assert self.release.wait(10)
        return 10

    def get_wch(self):
        return chr(self.getch())


def leaving(command, action, tool=True, writing=False, lease=""):
    """Ответ агента на command, пока консоль выполняет action: (ответ или ошибка, ушёл ли, дошла ли клавиша)."""
    ui = console(80, 25)
    ui.screen = Held()
    done = []

    def run():
        try:
            if tool:
                with agent.console_tool():
                    if writing:
                        ui.screen.waiting.set()
                        ui.screen.release.wait(10)
                    done.append(action(ui))
            else:
                done.append(action(ui))
        except ValueError as error:
            done.append(str(error))

    worker = threading.Thread(target=run, daemon=True)
    with patch.object(menu.host, "lease_holder", return_value=lease), patch.object(agent, "LEAVE_WAIT", 0.3):
        worker.start()
        assert ui.screen.waiting.wait(10)
        try:
            with agent.command_lock(command, threading.Event()) as granted:
                assert granted
                result = agent.execute([command])
        except ValueError as error:
            result = str(error)
        gone = agent.shutdown.is_set()
        ui.screen.release.set()
        worker.join(0.5)
        waits = worker.is_alive()
        # Перезагрузка не удалась: консоль работает дальше.
        agent.stay.set()
        worker.join(10)
        assert not worker.is_alive()
    page = "\n".join(ui.screen.rows) if waits else ""
    kind = agent.leaving
    agent.shutdown.clear()
    agent.stay.clear()
    agent.leaving = ""
    return result, gone, waits, kind, page


for command, kind, text in (("agent-leave", "reboot", "Перезагрузка"), ("agent-poweroff", "poweroff", "Выключение")):
    for action, tool in ((lambda ui: ui.choose("Меню", ["Пункт"]), True), (lambda ui: ui.choose("Меню", ["Пункт"]), False),
                         (lambda ui: ui.dialog("Вопрос", ["x"], ("Нет", "Да")), True), (lambda ui: ui.ask("Имя"), True)):
        result, gone, waits, left, page = leaving(command, action, tool)
        assert result == {"scheduled": True} and gone and waits and left == kind, (command, result, gone, waits, left)
        assert text + " по запросу сервера" in page, page
    # Консоль пишет на диск, идёт операция с разделами.
    for extra in (dict(writing=True), dict(lease="op")):
        result, gone, waits, left, page = leaving(command, lambda ui: "готово", **extra) if "writing" in extra else \
            leaving(command, lambda ui: ui.choose("Меню", ["Пункт"]), **extra)
        assert "Диск занят" in str(result) and not gone and not waits and not left, (command, extra, result)
# Замок дисков у команды сервера: уход отказывает, следующая команда ждёт.
with agent.lock, patch.object(agent, "LEAVE_WAIT", 0.3), patch.object(menu.host, "lease_holder", return_value=""):
    try:
        agent.leave("reboot")
        raise AssertionError("уход во время операции")
    except ValueError as error:
        assert "Диск занят" in str(error) and not agent.shutdown.is_set()
# Открытый инструмент: состояние отвечает сразу, остальные команды отказывают с причиной, а не ждут закрытия.
with agent.console_tool(), patch.object(agent, "TOOL_WAIT", 0.3):
    with agent.command_lock("agent-status", threading.Event()) as granted:
        assert granted
    try:
        with agent.command_lock("inspect", threading.Event()):
            raise AssertionError("команда прошла мимо замка")
    except ValueError as error:
        assert "открыт инструмент" in str(error)
assert not agent.lock.locked() and not agent.tool_open

# Очистка: отметки по группам, журнал этого сеанса не отмечается, без подтверждения ничего не удаляется.
import cleanup_menu

kept_info = dict(
    logs=[dict(name="20261222-140500-manual.log", size=2048, mtime=0, current=True),
          dict(name="20261221-090000-operator.log", size=4096, mtime=0, current=False),
          dict(name="20261220-090000-job.log", size=1024, mtime=0, current=False)],
    previous=dict(id="abc-65011712", size=62 << 20), esp_reason="", grub_reason="",
    grub=[dict(system=GRUB_UUID, name="Linux (pc)", id="0002-20261221-101500", time="2026-12-21 10:15",
               title="Пересборка меню", size=3000),
          dict(system="other", name="Другая", id="0001-20261220-101500", time="2026-12-20 10:15",
               title="Неполная копия", size=0)])


def cleanup_console(keys, size=(80, 25), errors=(), **extra):
    ui = console(*size, keys)
    kept = dict(copy.deepcopy(kept_info), **extra)
    with patch.object(cleanup_menu, "storage", side_effect=lambda cfg, params: dict(
            copy.deepcopy(kept), **(dict(removed={}, errors=list(errors)) if params["action"] == "clean" else {}))) as call:
        ui.cleanup()
    assert not menu.agent.lock.locked()
    return ui, [c.args[1] for c in call.call_args_list]


for size in ((60, 20), (80, 25), (160, 50)):
    # Все журналы разом (без идущего), предыдущая версия, копия второй системы, затем «Удалить».
    ui, calls = cleanup_console([32, D, D, D, D, D, 32, D, D, D, D, 32, 10, D, 10, 10], size)
    assert calls[0] == dict(action="kept") and calls[1] == dict(
        action="clean", logs=["20261221-090000-operator.log", "20261220-090000-job.log"], previous="abc-65011712",
        grub=[dict(system="other", id="0001-20261220-101500")]), calls
    assert "Отмеченное удалено" in "\n".join(ui.screen.rows)
# Отказ в подтверждении возвращает к тем же отметкам; Esc в списке - выход без удаления.
ui, calls = cleanup_console([32, 10, 10, 27])
assert len(calls) == 1 and "Отмечено: 2, 5 КиБ" in "\n".join(ui.screen.rows)
# Журнал этого сеанса и пустой выбор.
ui, calls = cleanup_console([D, 32, 27])
assert len(calls) == 1 and "журнал этого сеанса ещё пишется" in "\n".join(ui.screen.rows)
ui, calls = cleanup_console([10, 27])
assert "Отметьте, что удалить" in "\n".join(ui.screen.rows)
ui, calls = cleanup_console([32, 10, D, 10, 10], errors=["Раздел EFI только для чтения"])
assert "удалено не всё" in "\n".join(ui.screen.rows) and "только для чтения" in "\n".join(ui.screen.rows)
ui, calls = cleanup_console([10], logs=kept_info["logs"][:1], previous=None, grub=[], esp_reason="Раздел EFI неизвестен")
assert "Удалять нечего" in "\n".join(ui.screen.rows) and "Раздел EFI неизвестен" in "\n".join(ui.screen.rows)
assert cleanup_menu.log_title("свой файл.log") == "свой файл.log"
# Диск занят: список не открывается. Пункт главного меню - седьмой.
menu.agent.lock.acquire()
try:
    with patch.object(menu.agent, "lock") as busy:
        busy.acquire.return_value = False
        console(80, 25).cleanup()
    raise AssertionError("очистка при занятом диске")
except ValueError as error:
    assert "Диск занят" in str(error)
finally:
    menu.agent.lock.release()
ui = console(80, 25, [ord(TOOL_KEYS[TOOL_CLEANUP]), 10])
with patch.object(menu.agent, "boot_request", return_value={}), patch.object(menu, "serial"), \
        patch.object(menu.host, "lease_holder", return_value=""), \
        patch.object(ui, "cleanup", side_effect=SystemExit) as opened:
    try:
        ui.run()
    except SystemExit:
        pass
    opened.assert_called_once_with()
    assert menu.agent.activity == "cleanup"
menu.agent.activity = ""

# Диски и разделы: увеличение раздела, границы размера берутся из модели, шаги - в окне подтверждения.
GIB, MIB = 1 << 30, 1 << 20


def disk_part(path, start, size, fstype="ext4", **extra):
    value = dict(key=path, path=path, number=int(path[-1]), start=start, size=size, fstype=fstype, label="",
                 partlabel="", uuid="u" + path[-1], partuuid="pu" + path[-1], type="0fc63daf-8483-4772-8e79-3d69d8477de4",
                 parttype="", mountpoints=[], fstab_mount="", holders=[], extended=False, logical=False,
                 swap_active=False, used=GIB, attrs="", bootable=False)
    value.update(extra)
    return value


layout = dict(tools=dict(resize2fs=True, e2fsck=True, sfdisk_move=True, mkfs_ext4=True), busy={}, disks=[
    dict(path="/dev/sda", size=100 * GIB, sector=512, table="gpt", table_id="A", model="QEMU", ro=False,
         removable=False, fstype="", holders=[], first_usable=2048 * 512, last_usable=100 * GIB - 34 * 512,
         partitions=[disk_part("/dev/sda1", MIB, 512 * MIB, "vfat", mountpoints=["/boot/efi"]),
                     disk_part("/dev/sda3", 61 * GIB, 20 * GIB, label="data")])])
with patch.object(menu.host, "inspect", side_effect=lambda: copy.deepcopy(layout)), \
        patch.object(menu.host, "part_apply", return_value=dict(notes=["Готово"])) as part_apply:
    ui = console(80, 25, [10, D, 10, D, D, 10, *"\x1530000\n", D, 10, 10])
    ui.disks()
    steps = part_apply.call_args.args[0]["steps"]
    assert steps and "Изменения применены" in "\n".join(ui.screen.rows)
    # Смонтированный раздел без программ изменения ФС: понятная причина, а не ошибка ввода.
    ui = console(80, 25, [10, 10, D, D, 10])
    try:
        ui.disks()
        raise AssertionError("размер смонтированного vfat изменился")
    except ValueError as error:
        assert "смонтирован" in str(error) or "нельзя" in str(error) or "Нет программ" in str(error), error

# Шаги операций в журнале - строками, а не кортежами.
menu.agent.journal.clear()
menu.agent.step_record(0, "running", "Проверить ФС ext4 на /dev/sda3")
menu.agent.step_record(0, "done")
menu.agent.step_record(1, "running", "Метка «data»")
menu.agent.step_record(1, "failed", "e2label: код 1")
lines = [line[9:] for line in menu.agent.journal]
assert lines == ["Шаг 1: Проверить ФС ext4 на /dev/sda3", "Шаг 1 выполнен: Проверить ФС ext4 на /dev/sda3",
                 "Шаг 2: Метка «data»", "Шаг 2 не выполнен (Метка «data»): e2label: код 1"], lines

def checked(params):
    for step in params["steps"]:
        menu.host.step_mark(step["index"], "running", step["text"])
        menu.host.step_mark(step["index"], "done")
    return dict(notes=[])

menu.agent.journal.clear()
with patch.object(menu.host, "inspect", side_effect=lambda: copy.deepcopy(layout)), \
        patch.object(menu.host, "part_apply", side_effect=checked), \
        patch.object(menu.host, "step_mark", menu.agent.step_record):
    ui = console(80, 25, [10, D, 10, 10, D, 10, 10])
    ui.disks()
    page = "\n".join(ui.screen.rows)
    assert "Проверка завершена" in page and "ошибок не найдено" in page, page
assert menu.agent.journal and all("(" not in line[9:10] and "'" not in line for line in menu.agent.journal), \
    menu.agent.journal

# Esc при выборе загрузчика возвращает в меню той же записи, а не в список записей.
titles = []
with patch.object(menu.host, "efi_inspect", side_effect=lambda: copy.deepcopy(boot_info)), \
        patch.object(menu.host, "efi_apply") as apply:
    ui = console(80, 25, [10, D, D, D, D, D, D, 10, 27, 27, 27])
    original = ui.choose
    ui.choose = lambda title, *a, **k: titles.append(title) or original(title, *a, **k)
    ui.firmware()
    apply.assert_not_called()
assert [t.split(" ")[0] for t in titles] == ["Записи", "Boot0001", "Загрузчик", "Boot0001", "Записи"], titles


# Диск образа целиком: дерево, диск назначения, выравнивание, план с новой разметкой, подтверждение, запуск.
with patch.object(menu.agent, "ask_core", side_effect=ask), \
        patch.object(image_menu.host, "inspect", return_value=dict(disks=local)):
    menu.agent.connected.set()
    menu.agent.replies["r:done"] = dict(id="r:done", done=True, ok=True, warnings=[])
    on_disk = dict(disk="/dev/sda")
    answers["catalog"] = dict(id="c", directory="/data/images", items=[dict(
        image="pc1.dnoimg", name="pc1", created="", host="pc1", own=True, bytes=2 << 20,
        disks=[dict(path="/dev/sda", size=50 * GIB_, model="", table="gpt", whole=True)],
        partitions=[dict(efi, **on_disk), dict(part, **on_disk)])])
    answers["plan"] = lambda data: dict(
        id="p", active=True, plan_hash="hd", total=2 << 20, reason="", rows=[
            dict(key="sda1", total=1 << 20), dict(key="sda2", total=1 << 20)],
        disk=dict(reason="", table="gpt", warnings=["Разделы растянуты на 50 ГиБ: 2"], layout=[
            dict(number=1, start=1 << 20, size=512 << 20, fstype="vfat", key="sda1", label=""),
            dict(number=2, start=1 << 30, size=90 * GIB_, fstype="ext4", key="sda2", label="home")]))
    calls.clear()
    D = curses.KEY_DOWN
    ui = console(80, 25, [10,                       # образ
                          10,                       # «Диск /dev/sda целиком»
                          10,                       # диск назначения vda
                          D, 10,                    # выравнивание: растянуть последний раздел
                          curses.KEY_RIGHT, 10,     # подтверждение
                          10])                      # итог
    ui.restore()
    assert [kind for kind, _ in calls] == ["catalog", "plan", "restore"], calls
    disk = dict(image="/dev/sda", target="/dev/vda", align="last")
    assert calls[1][1] == dict(image="pc1.dnoimg", disk=disk)
    assert calls[2][1] == dict(image="pc1.dnoimg", disk=disk, plan_hash="hd")
    assert "Разделы восстановлены" in "\n".join(ui.screen.rows) and ui.job is None
    # Отдельные разделы: дерево без отметок, один раздел диска - обычное восстановление раздела; Esc с места
    # возвращает к выбору «что», затем к образам.
    calls.clear()
    answers["plan"] = dict(id="p", choices=[dict(value="replace:/dev/vda2", text="Заменить /dev/vda2", enabled=True,
                                                 reason="")], choice="replace:/dev/vda2", active=True, plan_hash="h",
                           warnings=[], mount="/home")
    titles = []
    ui = console(80, 25, [10, D, 10, 10, D, D, 32, 10, 27, 27, 27])
    original_choose = ui.choose
    ui.choose = lambda title, *a, **k: titles.append(title) or original_choose(title, *a, **k)
    ui.restore()
    assert [kind for kind, _ in calls] == ["catalog", "plan"] and "disk" not in calls[1][1]
    assert [t.split(".")[0] for t in titles] == ["Шаг 1 из 4", "Шаг 2 из 4", "Шаг 3 из 4", "Шаг 2 из 4",
                                                 "Шаг 1 из 4"], titles

# Установка с ISO хранилища сервера: каталог, язык, подтверждение, запрос install, ошибка запуска.
answers = [{"directory": "/data/iso", "items": [
    {"iso": "mos.iso", "name": "mos", "label": "MOS 13", "size": 4 << 30, "live_size": 1 << 30, "error": ""}]},
    {"id": "r2", "accepted": True}]
asked = []


def fake_ask(kind, data, timeout=120, cancel=None):
    asked.append((kind, dict(data)))
    return answers[len(asked) - 1]


with patch.object(image_menu.agent, "ask_core", fake_ask), \
        patch.object(image_menu.agent, "wait_reply", side_effect=ValueError("Нет LiveOS")):
    image_menu.agent.connected.set()
    try:
        ui = console(80, 25, [10, 10, 10, curses.KEY_RIGHT, 10, 10, 10])
        ui.install_network()
        # Прямая загрузка ISO: второй вариант выбора режима, экран на сервере не нужен.
        asked.clear()
        answers[:] = [dict(answers[0]), {"id": "r3", "accepted": True}]
        ui = console(80, 25, [10, 10, curses.KEY_DOWN, 10, curses.KEY_RIGHT, 10, 10, 10])
        ui.install_network()
        direct = [dict(data) for kind, data in asked if kind == "install"]
        answers[:] = [dict(answers[0]), {"id": "r2", "accepted": True}]
        asked.clear()
        ui = console(80, 25, [10, 10, 10, curses.KEY_RIGHT, 10, 10, 10])
        ui.install_network()
    finally:
        image_menu.agent.connected.clear()
assert direct == [{"iso": "mos.iso", "lang": "ru_RU", "screen": False}], direct
assert [kind for kind, _ in asked] == ["iso_catalog", "install"]
assert asked[1][1] == {"iso": "mos.iso", "lang": "ru_RU", "screen": True}
assert not image_menu.agent.console
# Задание DNO Recovery: во время шага F9 и F10 не действуют, после ошибки - обычный режим и перезагрузка.
import job_runner

menu.agent.profile = {"job": {"texts": ["Удаление раздела /dev/sda2 (btrfs, 60 ГиБ)",
                                        "Изменение размера /dev/sda3 до 30 ГиБ"]}}
for w, h in ((60, 20), (80, 25), (106, 33), (160, 50)):
    job_runner.state.clear()
    job_runner.state.update(id="j1", state="running", step=1, total=2, text="Изменение размера", error="",
                            steps=[["done", ""], ["running", ""]])
    ui = console(w, h, [curses.KEY_F9, curses.KEY_F10, curses.KEY_F4])
    assert ui.job_view() == 0
    page = "\n".join(ui.screen.rows)
    assert "Выполняется задание" in page and "Изменение размера" in page and "Не выключайте" in page
    assert "F9" not in page
    job_runner.state.update(state="failed", error="Шаг 2: нет места на диске", steps=[["done", ""], ["failed", "нет места"]])
    ui = console(w, h, [curses.KEY_F9])
    assert ui.job_view() == 1
    page = "\n".join(ui.screen.rows)
    assert "Задание не выполнено" in page and "нет места" in page and "F9" in page
    assert console(w, h, [curses.KEY_F10]).job_view() == 2
    menu.agent.journal[:] = ["10:00:00 Задание j1", LONG]
    ui = console(w, h, [curses.KEY_F4])
    assert ui.job_view() == 0
    assert "конец" in "\n".join(ui.screen.rows), "\n".join(ui.screen.rows)
job_runner.state.clear()

# Журнал целиком: весь сеанс (больше 300 строк экрана), новые сверху, длинные строки переносятся,
# PgDn листает, End - самые старые записи, новые записи не сдвигают листаемый вид.
import journal

journal.history.clear()
journal.history_start = 0
for n in range(400):
    journal.record(f"запись {n}")
journal.record("Длинная " + "строка " * 40 + "хвост")
ui = console(80, 25, [27])
ui.journal_view()
page = "\n".join(ui.screen.rows)
assert "хвост" in page and "Записей в сеансе: 401" in page and "запись 399" in page, page
assert all(len(row.rstrip()) <= 80 for row in ui.screen.rows)
ui = console(80, 25, [curses.KEY_NPAGE, 27])
ui.journal_view()
page = "\n".join(ui.screen.rows)
assert "запись 399" not in page and "Строки 19-36 из" in page, page
ui = console(80, 25, [curses.KEY_END, 27])
ui.journal_view()
page = "\n".join(ui.screen.rows)
assert "запись 0 " in page, page
assert "запись 399" not in page and "запись 380" not in page


class Growing(Screen):
    """Новая запись журнала между кадрами просмотра."""

    def getch(self):
        key = super().getch()
        journal.record("новая")
        return key


with patch.object(curses, "has_colors", return_value=False):
    ui = menu.Menu(Growing(80, 25, [curses.KEY_NPAGE, curses.KEY_NPAGE, 27]))
ui.next_refresh = float("inf")
ui.journal_view()
# Две страницы вниз и по новой записи после каждой: вид сдвинут на них, а не на страницу выше.
assert "Строки 39-56 из" in "\n".join(ui.screen.rows), "\n".join(ui.screen.rows)
menu.agent.profile = {}
# Длинная строка состояния бежит по кругу, пока она видна, экран перерисовывается чаще.
import ssl

import console as console_ui

menu.agent.status = ("Нет связи с сервером 192.168.1.209:8810: сервер не отвечает: адрес, сеть или брандмауэр "
                     "сервера. Повтор через 5 с")
frames, delays = [], []
for moment in (0.0, 1.0, 5.0, 12.0, 20.0, 26.0):
    ui = console(80, 25, [10])
    ui.screen.timeout = delays.append
    with patch.object(console_ui.time, "monotonic", return_value=moment):
        assert ui.choose("Меню", list(TOOLS), True) == 0
    frames.append(ui.screen.rows[2])
assert frames[0] == frames[1] and "Нет связи с сервером" in frames[0], frames[:2]
assert len(set(frames)) >= 4 and any("брандмау" in frame for frame in frames), frames
assert int(console_ui.TICKER_STEP * 1000) in delays
menu.agent.status = "Сервер на связи: 10.1.2.3"
delays.clear()
ui = console(80, 25, [10])
ui.screen.timeout = delays.append
ui.choose("Меню", list(TOOLS), True)
assert delays and set(delays) == {1000}, delays
# Причина отказа связи в строке состояния и DHCP с идентификатором системы.
agent = menu.agent
assert agent.link_error(TimeoutError()).startswith("сервер не отвечает")
assert "другой ключ" in agent.link_error(ssl.SSLCertVerificationError("certificate verify failed"))
assert "не принял" in agent.link_error(ssl.SSLError(1, "[SSL: TLSV1_ALERT_UNKNOWN_CA] tlsv1 alert unknown ca"))
assert "часы" in agent.link_error(ssl.SSLCertVerificationError(1, "certificate verify failed: certificate is not yet valid"))
with patch.object(agent.time, "time", return_value=0):
    assert "01.01.1970" in agent.clock_warning()
assert agent.clock_warning() == ""
assert "порт закрыт" in agent.link_error(ConnectionRefusedError())
base = ["udhcpc", "-i", "eth0", "-s", "/dhcp", "-q", "-n", "-t", "4"]
assert agent.dhcp_command("eth0", {}) == base
assert agent.dhcp_command("eth0", {"dhcp": True, "client_id": "none", "address": "192.168.1.106"}) == \
    base + ["-C", "-r", "192.168.1.106"]
assert agent.dhcp_command("eth0", {"dhcp": True, "client_id": "01525400aabbcc", "address": "bad"}) == \
    base + ["-x", "0x3d:01525400aabbcc"]
assert agent.dhcp_command("eth0", {"client_id": "01;reboot"}) == base
print("DNO Recovery console OK")
