"""Локальная консоль DNO Recovery."""

from __future__ import annotations

import curses
import os
import secrets
import subprocess
import threading
from contextlib import ExitStack
from pathlib import Path
from typing import Any

import agent
import diagnostics
import job_runner
import journal
from boot_menu import BootMenu
from cleanup_menu import CleanupMenu
from grub_menu import GrubMenu
from image_menu import ImageMenu
from disk_menu import DiskMenu
from console import (Back, TOOLS, TOOL_CLEANUP, TOOL_DISKS, TOOL_EFI, TOOL_IMAGES, TOOL_INSTALL, TOOL_JOURNAL, TOOL_NETWORK, network_info,
                     TOOL_POWEROFF, TOOL_SMART)
from profile_efi import start_session_log
import remote_clone as host

# stderr консоли (rootfs/init): после сбоя в нём трассировка, перезапущенная консоль переносит её в журнал.
CONSOLE_ERRORS = Path("/run/recovery.log")
# Отметка первого запуска консоли в этой загрузке.
CONSOLE_STARTED = Path("/run/dno-console-started")
# Экран консоли для ядра (agent.activity) по пункту меню.
ACTIVITY = {TOOL_INSTALL: "install", TOOL_IMAGES: "images", TOOL_DISKS: "disks", TOOL_EFI: "efi",
            TOOL_SMART: "smart", TOOL_JOURNAL: "menu", TOOL_CLEANUP: "cleanup", TOOL_NETWORK: "network"}


def note_restart() -> None:
    """Консоль запущена в этой загрузке не первый раз (прежний процесс упал): причина из stderr - в журнал,
    файл сеанса продолжается (profile_efi.session_log_name)."""
    restarted = CONSOLE_STARTED.exists()
    try:
        CONSOLE_STARTED.touch()
        lines = [line for line in CONSOLE_ERRORS.read_text(encoding="utf-8", errors="replace").splitlines()
                 if line.strip()]
    except OSError:
        lines = []
    if lines:
        journal.record(("Консоль перезапущена после сбоя: " if restarted else "Сообщения консоли: ") + lines[-1])
        journal.detail(lines[-80:])
        try:
            # init дописывает stderr следующего запуска в тот же файл (2>>).
            CONSOLE_ERRORS.write_text("")
        except OSError:
            pass
    elif restarted:
        journal.record("Консоль перезапущена")


def serial(text: str) -> None:
    try:
        with open("/dev/ttyS0", "w") as port:
            print(text, file=port)
    except OSError:
        pass


class Menu(BootMenu, CleanupMenu, GrubMenu, ImageMenu, DiskMenu):
    def __init__(self, screen: Any) -> None:
        super().__init__(screen)
        self.worker: threading.Thread | None = None
        # Приём прямого подключения ядра рядом с набором (ручной запуск): «Подключиться по IP» в окне оператора.
        self.listener: threading.Thread | None = None
        self.profile: dict[str, Any] = {}
        self.cancel = threading.Event()
        # Загрузка по запросу оператора (BootNext): на экране только общие сведения и журнал.
        self.operator = False
        # Восстановление или сохранение образа, начатое с этой консоли: номер итога, разделы, объём, начало.
        self.job: dict[str, Any] | None = None
        # В профиле есть пароль консоли: инструменты открываются после его ввода (вход оператора - без него).
        self.locked = False
        # Загрузка для задания DNO Recovery: экран задания, пока оно идёт или не выполнено.
        self.job_mode = False

    def unlock(self, cancel: bool = False) -> bool:
        """Пароль консоли из профиля (хэш ядра). cancel - Esc отменяет ввод, иначе экран ждёт верный пароль."""
        stored = self.profile.get("password", "")
        error = ""
        while stored:
            try:
                value = self.ask("Пароль консоли:", ("Recovery загружен вручную. Инструменты консоли защищены паролем, "
                                                     "который задан на сервере.",), error, secret=True)
            except Back:
                if cancel:
                    return False
                error = ""
                continue
            if host.check_console_password(stored, value):
                agent.record("Консоль открыта паролем")
                break
            agent.record("Неверный пароль консоли")
            error = "Неверный пароль"
        self.locked = False
        return True

    def reboot(self) -> None:
        if agent.lock.locked() or host.lease_holder():
            raise ValueError("Диск занят: дождитесь окончания операции")
        agent.announce_leaving("reboot")
        os.sync()
        subprocess.run(["reboot", "-f"], check=True)

    def diagnostics(self) -> None:
        disks = [n["path"] for n in host.lsblk_nodes() if n["type"] == "disk"]
        i = self.choose("Диагностика", [f"SMART   {disk}" for disk in disks] + ["Оборудование", "Сеть и сервер"])
        if i < 0:
            return
        if i == len(disks):
            self.refresh_info()
            lines = [*diagnostics.equipment(), "ОЗУ свободно: " + self.ram, *self.drives]
            if self.dialog("Оборудование", lines, ("Назад", "Сохранить на USB")) == 1:
                self.export_report(lines)
        elif i > len(disks):
            self.network_report()
        else:
            result = host.run(["smartctl", "-a", "-j", disks[i]], timeout=30, check=False)
            lines = diagnostics.smart_summary(result.stdout, result.returncode)
            action = self.dialog("SMART   " + disks[i], lines, ("Назад", "Полный отчёт", "Сводка на USB"))
            if action == 2:
                self.export_report([disks[i], *lines])
            elif action == 1:
                result = host.run(["smartctl", "-a", disks[i]], timeout=30, check=False)
                self.dialog(disks[i], (result.stdout + result.stderr).splitlines())

    def network_report(self) -> None:
        self.header("Диагностика сети")
        self.put(2, 2, "Проверка адреса, шлюза и маршрута...", self.accent)
        self.screen.refresh()
        lines = diagnostics.connection(network_info(), self.profile.get("peer", ""), agent.status)
        if self.dialog("Сеть и сервер", lines, ("Назад", "Сохранить на USB")) == 1:
            self.export_report(lines)

    def configure(self) -> None:
        cards = list(agent.interfaces().items())
        index = self.choose("Ethernet", [f"{dev}  {mac}" for mac, dev in cards] + ["Диагностика сети и сервера"])
        if index == len(cards):
            self.network_report()
            return
        if index < 0:
            return
        cfg = {}
        address = self.ask("IPv4 (пусто для DHCP)")
        if address:
            cfg = dict(address=address, prefix=self.ask("Префикс"), gateway=self.ask("Шлюз"), dns=self.ask("DNS"))
        else:
            # Карта из профиля получает адрес так же, как в системе (тот же идентификатор клиента DHCP).
            net = (getattr(self, "profile", None) or {}).get("network") or {}
            if net.get("dhcp") and net.get("mac") == cards[index][0]:
                cfg = dict(dhcp=True, client_id=net.get("client_id", ""), address=net.get("address", ""))
        self.header("Настройки сети")
        self.line(2, "Применение настроек IPv4..." if cfg and not cfg.get("dhcp") else "Получение адреса по DHCP...")
        self.screen.refresh()
        self.next_refresh = 0
        agent.network(cards[index][1], cfg)

    def connect_core(self, cfg: dict[str, Any]) -> None:
        """Вид загрузки и связь с ядром. При любом виде загрузки Recovery сам набирает ядро: ядро не хранит
        сеансы Recovery, и после его перезапуска сеанс возвращается только так. Задание от связи не зависит
        (ход видно в программе, когда ядро на связи)."""
        self.job_mode = cfg.get("boot") == "job"
        # Вход по запросу оператора (BootNext): хост ведёт ядро.
        self.operator = not self.job_mode and bool(cfg.get("peer") and cfg.get("automatic"))
        if cfg.get("peer"):
            self.start_workers(cfg, automatic=self.job_mode or self.operator)
        if self.job_mode:
            threading.Thread(target=self.run_job, args=(cfg,), name="job", daemon=True).start()

    @staticmethod
    def start_screen(cfg: dict[str, Any]) -> None:
        """Экран консоли для ядра (VNC в программе): принимает только ядро из профиля."""
        if not cfg.get("public_key_cert"):
            return
        try:
            import screen
        except Exception as error:  # noqa: BLE001 - без экрана консоли Recovery работает как прежде
            agent.record(f"Экран консоли: {error}")
            return
        try:
            screen.start(agent.tls_context(cfg["public_key_cert"], listen=True), agent.record,
                         int(cfg.get("screen_port") or screen.CONSOLE_PORT))
        except Exception as error:  # noqa: BLE001 - без экрана консоли Recovery работает как прежде
            agent.record(f"Экран консоли: {error}")

    def start_workers(self, cfg: dict[str, Any], automatic: bool = False) -> None:
        """Recovery сам набирает ядро (повторяя, пока оно не ответит) и рядом принимает прямое подключение
        ядра («Подключиться по IP», вход оператора). automatic - правило простоя входа оператора и задания:
        30 минут без связи с ядром по обоим каналам и без операции - перезагрузка."""
        self.worker = agent.start(dict(cfg, persistent=True), automatic, cancel=self.cancel)
        self.listener = agent.start(dict(cfg, listen=True, quiet=True), cancel=self.cancel)

    def operator_screen(self) -> None:
        """Сеанс оператора: журнал, переход в обычный режим и перезагрузка."""
        action = self.operator_view()
        try:
            if action == 0:
                self.journal_view("Журнал операций")
            elif action == 1:
                if self.choose("Перейти в обычный режим? Локальные инструменты меняют диски наравне с оператором.",
                               ["Отмена", "Обычный режим"], section="Сеанс оператора") == 1 and self.unlock(cancel=True):
                    self.operator = False
                    agent.record("Обычный режим консоли")
            elif self.choose("Перезагрузить компьютер? Сеанс оператора завершится.",
                             ["Отмена", "Перезагрузить"], section="Перезагрузка") == 1:
                if agent.lock.locked() or host.lease_holder():
                    raise ValueError("Диск занят: дождитесь окончания операции оператора")
                agent.announce_leaving("reboot")
                os.sync()
                subprocess.run(["reboot", "-f"], check=True)
        except Exception as error:
            agent.record(str(error))
            self.choose("Ошибка", str(error).splitlines() or ["Ошибка"], section="Сеанс оператора")

    def run_job(self, cfg: dict[str, Any]) -> None:
        """Задание: выполнено - возврат в систему; ошибка - Recovery ждёт оператора (экран задания)."""
        if job_runner.run(cfg):
            agent.announce_leaving("reboot")
            try:
                job_runner.return_to_system(cfg)
            except Exception as error:  # noqa: BLE001 - перезагрузку можно выполнить с консоли
                agent.record(f"Перезагрузка не выполнена: {error}")
        else:
            agent.mode = "operator"

    def job_screen(self) -> None:
        """Экран задания: журнал, после ошибки - переход в обычный режим и перезагрузка."""
        action = self.job_view()
        try:
            if action == 0:
                self.journal_view("Задание DNO Recovery")
            elif action == 1:
                if self.choose("Перейти в обычный режим? Локальные инструменты меняют диски наравне с оператором.",
                               ["Отмена", "Обычный режим"], section="Задание DNO Recovery") == 1 \
                        and self.unlock(cancel=True):
                    self.job_mode = False
                    agent.record("Обычный режим консоли")
            elif self.choose("Перезагрузить компьютер?", ["Отмена", "Перезагрузить"],
                             section="Задание DNO Recovery") == 1:
                self.reboot()
        except Exception as error:
            agent.record(str(error))
            self.choose("Ошибка", str(error).splitlines() or ["Ошибка"], section="Задание DNO Recovery")

    def read_identity(self) -> None:
        """Признаки машины для сопоставления с хостом списка (MAC, DMI, machine-id системы с её корня).
        Корень подключается только для чтения на время чтения, под замком дисков."""
        try:
            agent.identity = host.host_identity()
            with agent.lock:
                if host.lease_holder():
                    return
                with host.SystemFstab() as fstab:
                    if fstab:
                        agent.identity = host.host_identity(host.AGENT_SYSROOT)
        except Exception as error:  # noqa: BLE001 - без признаков ядро сопоставит хост по адресу
            agent.record(f"Признаки машины: {error}")

    def startup(self, step: int, detail: str = "") -> None:
        """Показывает фактический этап до блокирующего вызова."""
        self.header("Подготовка системы")
        for i, label in enumerate(("Обнаружение устройств", "Чтение профиля Recovery",
                                   "Настройка сети", "Запуск служб")):
            mark = "[+]" if i < step else "[>]" if i == step else "[ ]"
            self.put(4 + 2*i, 4, f"{mark}  {label}", self.good if i < step else self.accent if i == step else 0)
        self.put(13, 4, detail, self.bright)
        self.screen.refresh()

    def run(self) -> None:
        self.startup(1)
        if agent.clock_warning():
            agent.record(agent.clock_warning())
        try:
            self.profile = cfg = agent.boot_request()
            self.locked = bool(cfg.get("password"))
            if cfg:
                net = cfg["network"]
                if net:
                    try:
                        dev = agent.interfaces()[net["mac"]]
                        self.startup(2, dev + ("   Получение адреса по DHCP..." if net.get("dhcp") else "   IPv4"))
                        agent.network(dev, net)
                    except Exception as error:
                        agent.record("Сеть: " + str(error))
                self.startup(3)
                host.write_json(host.AGENT_CONFIG, {"method": "recovery", "root": cfg.get("root", {})})
                agent.profile = cfg
                agent.mode = cfg.get("boot") or "manual"
                agent.automatic_boot = bool(cfg.get("automatic"))
                if cfg.get("boot") != "job":
                    threading.Thread(target=self.read_identity, name="identity", daemon=True).start()
                start_session_log(cfg, lambda: agent.lock.locked() or bool(host.lease_holder()))
                self.start_screen(cfg)
                self.connect_core(cfg)
        except Exception as error:
            agent.record(str(error))
        serial("DNO Recovery ready")
        while True:
            if self.job_mode:
                agent.activity = "job"
                self.job_screen()
                continue
            if self.operator:
                agent.activity = "operator"
                self.operator_screen()
                continue
            if self.locked:
                agent.activity = "locked"
                self.unlock()
                continue
            agent.activity = "menu"
            i = self.choose("Обслуживание", [title for title, _ in TOOLS], True)
            agent.activity = ACTIVITY.get(i, "menu")
            try:
                if i == TOOL_JOURNAL:
                    self.journal_view()
                    continue
                if i == TOOL_IMAGES and self.job and self.job["done"]:
                    self.job_progress()
                    continue
                if agent.lock.locked() or host.lease_holder():
                    raise ValueError("Диск занят: идёт операция с сервера. Дождитесь её окончания, ход - в журнале (F4)")
                if i == TOOL_IMAGES:
                    # Запросы к ядру выполняет поток агента под тем же замком: держать его нельзя.
                    self.images()
                    continue
                if i == TOOL_CLEANUP:
                    self.cleanup()
                    continue
                if i == TOOL_INSTALL:
                    where = self.choose("Установка МОС", ["С сервера (по сети)",
                                                          "С DVD, USB или файла ISO на этом компьютере"])
                    if where < 0:
                        continue
                    if where == 0:
                        # Запросы к ядру выполняет поток агента под тем же замком: держать его нельзя.
                        self.install_network()
                        continue
                boot = self.firmware
                if i == TOOL_EFI:
                    where = self.choose("Что настроить", ["Записи загрузки UEFI (меню прошивки)",
                                                          "Меню GRUB установленной системы"])
                    if where < 0:
                        continue
                    boot = (self.firmware, self.grub)[where]
                with agent.lock:
                    if i in (TOOL_DISKS, TOOL_EFI, TOOL_NETWORK):
                        {TOOL_DISKS: self.disks, TOOL_EFI: boot, TOOL_NETWORK: self.configure}[i]()
                    elif i == TOOL_INSTALL:
                        import live
                        device, file = self.iso_source()
                        where = f"{device}:/{file}" if file else device
                        if self.choose(where, ["Отмена", "Запустить МОС из RAM"]) == 1:
                            live.local(device, file)
                    elif i == TOOL_SMART:
                        self.diagnostics()
                    elif self.dialog("Выключить компьютер?" if i == TOOL_POWEROFF else "Перезагрузить компьютер?",
                                     ["Recovery завершится, несохранённые изменения UEFI будут потеряны."],
                                     ("Отмена", "Выключить" if i == TOOL_POWEROFF else "Перезагрузить")) == 1:
                        agent.announce_leaving("poweroff" if i == TOOL_POWEROFF else "reboot")
                        os.sync()
                        subprocess.run(["poweroff" if i == TOOL_POWEROFF else "reboot", "-f"], check=True)
            except Back:
                continue
            except Exception as error:
                agent.record(str(error))
                self.dialog("Ошибка", str(error).splitlines() or ["Ошибка"])


def main(tty: Any) -> None:
    """Выбор экрана до запуска агента. При отказе графики не повторяем задание или вход."""
    with ExitStack() as stack:
        display = tty
        if "dno.text" not in host.read_text("/proc/cmdline").split() and not Path("/run/dno-text").exists():
            try:
                from display import Display
                display = Display(tty, stack)
                serial(f"DNO graphics {display.fb.width}x{display.fb.height}")
            except Exception as error:
                stack.close()
                serial(f"DNO text: {error}")
                agent.record(f"Текстовый режим: {error}")
        Menu(display).run()


if __name__ == "__main__":
    host.write_json(host.AGENT_MARK, dict(method="recovery", op=secrets.token_hex(8)))
    host.write_json(host.AGENT_CONFIG, dict(method="recovery"))
    host.step_mark = agent.step_record
    journal.install_excepthook()
    note_restart()
    try:
        curses.wrapper(main)
    except BaseException as error:
        if not isinstance(error, (KeyboardInterrupt, SystemExit)):
            journal.record(f"Сбой консоли: {type(error).__name__}: {error}")
            # Строки, ещё не записанные на ESP; трассировку перезапущенная консоль возьмёт из stderr.
            if not agent.lock.locked() and not host.lease_holder():
                agent.flush_log()
        raise
