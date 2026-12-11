"""Проверка передачи управления ядру с DVD в виртуальной машине без системного диска."""

import time
from pathlib import Path

import live

assert Path("/sys/class/dmi/id/sys_vendor").read_text().strip() == "QEMU"
live.ARGS += " console=ttyS0,115200 loglevel=7 rd.break=pre-mount"
live.local("/dev/sr0")
time.sleep(30)
