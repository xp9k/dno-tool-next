"""Запуск LiveOS с ISO 9660 или временного HTTPS-источника ядра."""

from __future__ import annotations

import base64
import hashlib
import ipaddress
import os
import re
import shlex
import shutil
import ssl
import subprocess
import threading
import time
import urllib.request
from pathlib import Path, PurePosixPath
from typing import Any

import agent
import remote_clone as host

KERNEL = Path("/run/vmlinuz")
INITRD = Path("/run/initrd")
ARGS = "ro rd.live.image systemd.unit=anaconda.target"
LANGS = ("ru_RU", "en_US")


def lang_args(lang: str = "ru_RU") -> str:
    """Язык установщика: только известные значения, иначе русский."""
    lang = lang if lang in LANGS else "ru_RU"
    return f"inst.lang={lang}.UTF-8 locale.LANG={lang}.UTF-8"


def check_memory(size: int) -> None:
    available = int(Path("/proc/meminfo").read_text().split("MemAvailable:")[1].split()[0]) * 1024
    if available < size + 2 * 1024 ** 3:
        raise ValueError("Недостаточно RAM для LiveOS и установщика")
    if not host.kexec_support()["ok"]:
        raise ValueError("kexec недоступен")


def progress(message: str) -> None:
    agent.status = message
    agent.record(message)


def live_hooks() -> dict[str, bytes]:
    # В МОС 12 и 13 каталоги хуков различаются.
    files = {"dno-network": Path(__file__).with_name("live-init").read_bytes()}
    for root in ("lib", "var/lib"):
        hooks = root + "/dracut/hooks/"
        files[hooks + "pre-pivot/80-dno.sh"] = b"#!/bin/sh\n/dno-network --pivot\n"
        files[hooks + "emergency/01-dno.sh"] = b"#!/bin/sh\n/dno-network --emergency\n"
    return files


def launch(args: str, lang: str = "ru_RU") -> None:
    progress("Подготовка ядра МОС к запуску")
    host.run(["kexec", "-l", str(KERNEL), "--initrd=" + str(INITRD),
              "--append=" + ARGS + " " + lang_args(lang) + " " + args])

    def enter() -> None:
        agent.announce_leaving("iso", 3)
        os.sync()
        try:
            subprocess.run(["kexec", "-e"], check=True)
        except (OSError, subprocess.CalledProcessError) as error:
            progress(f"Ошибка запуска kexec: {error}")

    progress("Переход в установщик МОС")
    threading.Thread(target=enter, daemon=True).start()


def local(device: str, file: str = "") -> None:
    """Образ ISO, записанный на отдельный носитель, или файл ISO на разделе (file - путь внутри раздела)."""
    if not device.startswith("/dev/") or not Path(device).is_block_device():
        raise ValueError("Нужен блочный носитель")
    probe = host.blkid(device)
    uuid = probe.get("uuid") or ""
    if not re.fullmatch("[0-9A-Fa-f-]+", uuid):
        raise ValueError("Не найден UUID носителя")
    top = Path("/run/iso")
    top.mkdir(exist_ok=True)
    part = Path("/run/iso-part")
    loop = ""
    if file:
        rel = PurePosixPath(file)
        if rel.is_absolute() or ".." in rel.parts or rel.suffix.lower() != ".iso":
            raise ValueError("Нужен файл .iso внутри раздела")
        part.mkdir(exist_ok=True)
        host.run(["mount", "-o", "ro,nosuid,nodev,noexec", device, str(part)])
    try:
        if file:
            loop = host.run(["losetup", "-r", "-f", "--show", str(part / file)]).stdout.strip()
        host.run(["mount", "-t", "iso9660", "-o", "ro,nosuid,nodev,noexec", loop or device, str(top)])
        try:
            size = (top / "LiveOS/squashfs.img").stat().st_size
            check_memory(size)
            shutil.copyfile(top / "vmlinuz0", KERNEL)
            shutil.copyfile(top / "initrd0.img", INITRD)
        finally:
            host.run(["umount", str(top)])
    finally:
        if loop:
            host.run(["losetup", "-d", loop], check=False)
        if file:
            host.run(["umount", str(part)], check=False)
    # Штатный rd.live.ram в МОС 12 пишет в ограниченный /run и не проверяет короткую копию.
    # Подключаем отдельный tmpfs. Образ поступает в штатный обработчик dracut одним файлом.
    hook = """#!/bin/sh
if [ -x /sbin/dmsquash-live-root ] && [ ! -e /dno-original ]; then
    cp /sbin/dmsquash-live-root /dno-original && mount --bind /dno-local /sbin/dmsquash-live-root || die "DNO LiveOS hook"
fi
"""
    if file:
        # dracut находит раздел по UUID его ФС, файл ISO подключается через loop внутри initramfs.
        media = f"""mkdir -p /run/dno-part
mount -t {probe.get("fstype") or "auto"} -o ro "$1" /run/dno-part
stage=iso
mount -t iso9660 -o ro,loop /run/dno-part/{shlex.quote(file)} /run/dno-media"""
        release = "umount /run/dno-media\numount /run/dno-part"
    else:
        media = 'mount -t iso9660 -o ro "$1" /run/dno-media'
        release = "umount /run/dno-media"
    script = f"""#!/bin/sh
set -eu
stage=mount
trap 'rc=$?; [ "$rc" = 0 ] || /dno-network --log "ERROR at $stage (exit $rc)"' EXIT
/dno-network --log "Mounting local ISO"
mkdir -p /run/dno-media /run/initramfs/dno
{media}
mount -t tmpfs -o size={size + 1048576} tmpfs /run/initramfs/dno
stage=copy
/dno-network --log "Copying {size // 1048576} MiB into RAM"
cp /run/dno-media/LiveOS/squashfs.img /run/initramfs/dno/root.img
stage=size
test "$(stat -c %s /run/initramfs/dno/root.img)" = "{size}"
{release}
echo 'DNO LiveOS copied' >/dev/kmsg
stage=root
/dno-network --log "Image size OK. Preparing LiveOS root"
/dno-original /run/initramfs/dno/root.img
"""
    append_archive({**live_hooks(), "lib/dracut/hooks/pre-udev/01-dno.sh": hook.encode(),
                    "var/lib/dracut/hooks/pre-udev/01-dno.sh": hook.encode(), "dno-local": script.encode()})
    launch("root=live:UUID=" + uuid)


def append_archive(files: dict[str, bytes]) -> None:
    """Второй архив newc загружается ядром после штатного initramfs."""
    with INITRD.open("ab") as out:
        for i, (name, data) in enumerate([*files.items(), ("TRAILER!!!", b"")], 1):
            mode = 0o100600 if name.endswith((".pem", ".der")) else 0o100755
            fields = [i, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0]
            out.write(b"\0" * (-out.tell() % 4))
            out.write(("070701" + "".join(f"{n:08x}" for n in fields) + name + "\0").encode())
            out.write(b"\0" * (-out.tell() % 4))
            out.write(data)
        out.write(b"\0" * (-out.tell() % 512))


def prepare(params: dict[str, Any], public_cert: str) -> None:
    """При смене ядра LiveOS скачивает сам dracut, до обращения к целевым дискам."""
    # screen: false - прямая загрузка ISO: службы экрана dno-tool в initramfs не кладутся.
    screen = params.get("screen") is not False
    if screen and (params.get("screen_tls") is not True or not public_cert):
        raise ValueError("Для защищённого экрана обновите программу на сервере")
    progress("Проверка памяти и сети для МОС")
    check_memory(params["size"])
    url = params["url"]
    if not re.fullmatch(r"https://[0-9.]+:\d+/[a-f0-9]{48}/", url):
        raise ValueError("Неверный адрес LiveOS")
    peer = str(ipaddress.IPv4Address(url.split("/")[2].split(":")[0]))
    net = host.agent_network(peer)
    if not net["ok"]:
        raise ValueError(net["reason"])
    context = ssl.create_default_context(cadata=params["cert"])
    for name, path in (("kernel", KERNEL), ("initrd", INITRD)):
        progress("Загрузка " + name)
        with urllib.request.urlopen(url + name, context=context, timeout=90) as response, path.open("wb") as out:
            shutil.copyfileobj(response, out)
        progress("Проверка SHA-256 " + name)
        with path.open("rb") as handle:
            if hashlib.file_digest(handle, "sha256").hexdigest() != params[name]:
                raise ValueError("Контрольная сумма " + name)
    digest = params["digest"]
    if not re.fullmatch("[a-f0-9]{64}", digest):
        raise ValueError("Нужна SHA-256 LiveOS")
    # В МОС 13 /usr доступен только на чтение. Временное подключение действует только в initramfs.
    hook = b'#!/bin/sh\n/dno-network --init\nmount --bind /dno-network /sbin/livenetroot || die "DNO LiveOS network hook"\n'
    files = {
        **live_hooks(),
        "dno-url": url.encode(),
        "dno-size": str(int(params["size"])).encode(),
        "dno-digest": digest.encode(),
        "busybox": Path("/usr/bin/busybox").read_bytes(),
        "dno.crt": params["cert"].encode(),
        "dno-fix.sh": (host.INSTALL_NETWORK_FIX + 'install_network_fix "$1"\n').encode("ascii"),
    }
    if screen:
        files.update({
            "dno-agent.pem": Path("/agent.pem").read_bytes(),
            "dno-core.der": base64.b64decode(public_cert, validate=True),
            "dno-screen.py": host.INSTALL_SCREEN_SOURCE.encode(),
            "dno-screen-port": str(int(params.get("screen_port") or host.INSTALL_SCREEN_PORT)).encode("ascii"),
            "dno-screen-setup": host.INSTALL_SCREEN_SETUP.encode("ascii"),
        })
    for root in ("lib", "var/lib"):
        hooks = root + "/dracut/hooks/"
        files[hooks + "pre-udev/01-dno.sh"] = hook
    append_archive(files)
    mask = ipaddress.IPv4Network("0.0.0.0/" + str(net["prefix"])).netmask
    dns = " ".join("nameserver=" + str(ipaddress.IPv4Address(line.split()[1]))
                   for line in Path("/etc/resolv.conf").read_text().splitlines() if line.startswith("nameserver "))
    # Карта - по MAC (BOOTIF), без ifname=: установщик переносит переименование в новую систему.
    # Имя компьютера не задаётся: его выбирает установщик или сценарий установки образа.
    mac = str(net["mac"]).lower()
    if not re.fullmatch(r"(?:[0-9a-f]{2}:){5}[0-9a-f]{2}", mac):
        raise ValueError("Неверный MAC сетевой карты: " + mac)
    launch(f"root=live:https://{peer}/squashfs.img inst.graphical rd.neednet=1 BOOTIF=01-{mac.replace(':', '-')} "
           f"{dns} ip={net['address']}::{net['gateway']}:{mask}:::none", str(params.get("lang") or "ru_RU"))
