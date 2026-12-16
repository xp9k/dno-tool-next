"""Локальная консоль DNO Recovery."""

from __future__ import annotations

import curses
import os
import secrets
import subprocess
import threading
from typing import Any

import agent
from boot_menu import BootMenu
from image_menu import ImageMenu
from disk_menu import DiskMenu
from console import (Back, TOOLS, TOOL_DISKS, TOOL_EFI, TOOL_IMAGES, TOOL_INSTALL, TOOL_JOURNAL, TOOL_NETWORK,
                     TOOL_POWEROFF, TOOL_SMART)
import remote_clone as host


def serial(text: str) -> None:
    try:
        with open("/dev/ttyS0", "w") as port:
            print(text, file=port)
    except OSError:
        pass


class Menu(BootMenu, ImageMenu, DiskMenu):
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
        os.sync()
        subprocess.run(["reboot", "-f"], check=True)

    def diagnostics(self) -> None:
        disks = [n["path"] for n in host.lsblk_nodes() if n["type"] == "disk"]
        i = self.choose("Диагностика SMART", disks)
        if i >= 0:
            result = host.run(["smartctl", "-a", disks[i]], check=False)
            self.choose(disks[i], (result.stdout + result.stderr).splitlines())

    def configure(self) -> None:
        cards = list(agent.interfaces().items())
        index = self.choose("Ethernet", [f"{dev}  {mac}" for mac, dev in cards])
        if index < 0:
            return
        cfg = {}
        address = self.ask("IPv4 (пусто для DHCP)")
        if address:
            cfg = dict(address=address, prefix=self.ask("Префикс"), gateway=self.ask("Шлюз"), dns=self.ask("DNS"))
        self.header("Настройки сети")
        self.line(2, "Применение настроек IPv4..." if cfg else "Получение адреса по DHCP...")
        self.screen.refresh()
        self.next_refresh = 0
        agent.network(cards[index][1], cfg)

    def start_workers(self, cfg: dict[str, Any]) -> None:
        """Ручной запуск: Recovery сам набирает ядро (повторяя, пока оно не ответит) и рядом принимает
        прямое подключение ядра («Подключиться по IP», прежние версии dno-tool)."""
        self.worker = agent.start(dict(cfg, persistent=True), cancel=self.cancel)
        self.listener = agent.start(dict(cfg, listen=True, quiet=True), cancel=self.cancel)

    def operator_screen(self) -> None:
        """Сеанс оператора: журнал, переход в обычный режим и перезагрузка."""
        action = self.operator_view()
        try:
            if action == 0:
                self.choose("Журнал", agent.journal[::-1] or ["Пусто"], section="Журнал операций")
            elif action == 1:
                if self.choose("Перейти в обычный режим? Локальные инструменты меняют диски наравне с оператором.",
                               ["Отмена", "Обычный режим"], section="Сеанс оператора") == 1 and self.unlock(cancel=True):
                    self.operator = False
                    agent.record("Обычный режим консоли")
            elif self.choose("Перезагрузить компьютер? Сеанс оператора завершится.",
                             ["Отмена", "Перезагрузить"], section="Перезагрузка") == 1:
                if agent.lock.locked() or host.lease_holder():
                    raise ValueError("Диск занят: дождитесь окончания операции оператора")
                os.sync()
                subprocess.run(["reboot", "-f"], check=True)
        except Exception as error:
            agent.record(str(error))
            self.choose("Ошибка", str(error).splitlines() or ["Ошибка"], section="Сеанс оператора")

    def run(self) -> None:
        try:
            self.profile = cfg = agent.boot_request()
            self.locked = bool(cfg.get("password"))
            if cfg:
                net = cfg["network"]
                if net:
                    try:
                        dev = agent.interfaces()[net["mac"]]
                        agent.network(dev, net)
                    except Exception as error:
                        agent.record("Сеть: " + str(error))
                host.write_json(host.AGENT_CONFIG, {"method": "recovery", "root": cfg.get("root", {})})
                agent.automatic_boot = bool(cfg.get("automatic"))
                if cfg.get("peer") and cfg.get("automatic"):
                    # Вход по запросу оператора (BootNext): ядро подключается к Recovery само.
                    self.worker = agent.start(dict(cfg, listen=True), True, cancel=self.cancel)
                    self.operator = True
                elif cfg.get("peer"):
                    self.start_workers(cfg)
        except Exception as error:
            agent.record(str(error))
        serial("DNO Recovery ready")
        while True:
            if self.operator:
                self.operator_screen()
                continue
            if self.locked:
                self.unlock()
                continue
            i = self.choose("Обслуживание", [title for title, _ in TOOLS], True)
            try:
                if i == TOOL_JOURNAL:
                    self.choose("Журнал", agent.journal[::-1] or ["Пусто"])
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
                if i == TOOL_INSTALL:
                    where = self.choose("Установка МОС", ["С сервера (по сети)",
                                                          "С DVD, USB или файла ISO на этом компьютере"])
                    if where < 0:
                        continue
                    if where == 0:
                        # Запросы к ядру выполняет поток агента под тем же замком: держать его нельзя.
                        self.install_network()
                        continue
                with agent.lock:
                    if i in (TOOL_DISKS, TOOL_EFI, TOOL_NETWORK):
                        {TOOL_DISKS: self.disks, TOOL_EFI: self.firmware, TOOL_NETWORK: self.configure}[i]()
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
                        os.sync()
                        subprocess.run(["poweroff" if i == TOOL_POWEROFF else "reboot", "-f"], check=True)
            except Back:
                continue
            except Exception as error:
                agent.record(str(error))
                self.dialog("Ошибка", str(error).splitlines() or ["Ошибка"])


if __name__ == "__main__":
    host.write_json(host.AGENT_MARK, dict(method="recovery", op=secrets.token_hex(8)))
    host.write_json(host.AGENT_CONFIG, dict(method="recovery"))
    host.step_mark = agent.step_record
    curses.wrapper(lambda screen: Menu(screen).run())
