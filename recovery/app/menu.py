"""Локальная консоль DNO Recovery."""

from __future__ import annotations

import curses
import ipaddress
import os
import re
import secrets
import subprocess
import threading
from typing import Any

import agent
from boot_menu import BootMenu
from image_menu import ImageMenu
from disk_menu import DiskMenu
from console import Back, TOOLS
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
        # Восстановление из образа, начатое с этой консоли: номер итога, объём, образ, место, начало.
        self.restoring: dict[str, Any] | None = None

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

    def pair(self) -> None:
        if not self.profile.get("public_key_cert"):
            raise ValueError("Нет ключа ядра: нет EFI/DNO/recovery.conf на разделе загрузки (причина - в журнале, F4).")
        self.next_refresh = 0
        self.refresh_info()
        address = self.net[0].split("/")[0]
        if not address or self.net[3]:
            raise ValueError("Нет подключения. Нажмите F2 и настройте Ethernet.")
        if self.worker and self.worker.is_alive():
            if agent.connected.is_set():
                raise ValueError("Ядро dno-tool уже подключено")
            if self.choose("Recovery сам подключается к ядру по профилю. Указать другой адрес ядра?",
                           ["Продолжить подключение", "Другой адрес"]) != 1:
                return
            if agent.connected.is_set():
                raise ValueError("Связь с dno-tool восстановлена")
            self.stop_workers()
        agent.status = "Локальный режим"
        self.cancel = threading.Event()
        hints = (
            "Ядро dno-tool принимает подключения Recovery само, в окне программы ничего делать не нужно.",
            "Адрес - IPv4 компьютера с dno-tool, порт по умолчанию 8810.",
            f"IP этой машины: {address}.",
        )
        peer = self.profile["peer"]
        error = ""
        while True:
            peer = self.ask("1 / 2    IPv4 компьютера оператора (ядра)", hints, error, peer)
            try:
                ip = ipaddress.IPv4Address(peer)
                if not (ip.is_loopback or ip.is_unspecified or ip.is_multicast):
                    break
            except ValueError:
                pass
            error = "Укажите IPv4 ядра, например 192.168.1.20"
        port = str(self.profile["port"])
        error = ""
        while True:
            port = self.ask("2 / 2    Порт ядра", hints, error, port)
            if re.fullmatch("[0-9]{1,5}", port) and 1 <= int(port) <= 65535:
                break
            error = "Порт должен быть числом от 1 до 65535"
        if self.choose(f"Разрешить ядру {peer}:{port} управление дисками и установку ОС?",
                       ["Отмена", "Подключить dno-tool"]) == 1:
            self.start_workers(dict(peer=peer, port=int(port), public_key_cert=self.profile["public_key_cert"]))

    def start_workers(self, cfg: dict[str, Any]) -> None:
        """Ручной запуск и F3: Recovery сам набирает ядро (повторяя, пока оно не ответит) и рядом принимает
        прямое подключение ядра («Подключиться по IP», прежние версии dno-tool)."""
        self.worker = agent.start(dict(cfg, persistent=True), cancel=self.cancel)
        self.listener = agent.start(dict(cfg, listen=True, quiet=True), cancel=self.cancel)

    def stop_workers(self) -> None:
        self.cancel.set()
        for worker in (self.worker, self.listener):
            if worker is not None:
                worker.join(timeout=2)
        if any(worker is not None and worker.is_alive() for worker in (self.worker, self.listener)):
            raise ValueError("Завершается подключение. Повторите F3 через несколько секунд.")

    def operator_screen(self) -> None:
        """Сеанс оператора: журнал, переход в обычный режим и перезагрузка."""
        action = self.operator_view()
        try:
            if action == 0:
                self.choose("Журнал", agent.journal[::-1] or ["Пусто"], section="Журнал операций")
            elif action == 1:
                if self.choose("Перейти в обычный режим? Локальные инструменты меняют диски наравне с оператором.",
                               ["Отмена", "Обычный режим"], section="Сеанс оператора") == 1:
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
            i = self.choose("Обслуживание", [title for title, _ in TOOLS], True)
            try:
                if i == 5:
                    self.choose("Журнал", agent.journal[::-1] or ["Пусто"])
                    continue
                if i == 6 and self.restoring:
                    self.restore_progress()
                    continue
                if agent.lock.locked() or host.lease_holder():
                    raise ValueError("Диск занят: идёт операция dno-tool. Дождитесь её окончания, ход - в журнале (F4)")
                if i == 6:
                    # Запросы к ядру выполняет поток агента под тем же замком: держать его нельзя.
                    self.images()
                    continue
                if i == 4:
                    where = self.choose("Установка МОС", ["С компьютера dno-tool (по сети)",
                                                          "С DVD, USB или файла ISO на этом компьютере"])
                    if where < 0:
                        continue
                    if where == 0:
                        # Запросы к ядру выполняет поток агента под тем же замком: держать его нельзя.
                        self.install_network()
                        continue
                with agent.lock:
                    if i < 4:
                        [self.disks, self.firmware, self.configure, self.pair][i]()
                    elif i == 4:
                        import live
                        device, file = self.iso_source()
                        where = f"{device}:/{file}" if file else device
                        if self.choose(where, ["Отмена", "Запустить МОС из RAM"]) == 1:
                            live.local(device, file)
                    elif i == 7:
                        self.diagnostics()
                    elif self.dialog("Выключить компьютер?" if i == 9 else "Перезагрузить компьютер?",
                                     ["Recovery завершится, несохранённые изменения UEFI будут потеряны."],
                                     ("Отмена", "Выключить" if i == 9 else "Перезагрузить")) == 1:
                        os.sync()
                        subprocess.run(["poweroff" if i == 9 else "reboot", "-f"], check=True)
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
