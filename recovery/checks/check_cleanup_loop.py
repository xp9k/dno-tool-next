"""Очистка на loop-образе с настоящими FAT и ext4: журналы сеансов, предыдущая версия Recovery и копии настроек
GRUB. Диски машины не трогаются, образ - в /var/tmp, запуск от root (WSL dno-build):

    PYTHONPATH=recovery/app:core/hosts/clone:. python3 -B recovery/checks/check_cleanup_loop.py

Нет mkfs.fat на машине - путь к нему в переменной MKFS_FAT (есть в каталоге сборки образа Recovery).
"""

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

import remote_clone as host
import journal
import profile_efi
import storage

MIB = 1024 * 1024


def sh(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, stdout=subprocess.PIPE, universal_newlines=True,
                          **kwargs).stdout.strip()


def value(device, tag):
    return sh("blkid", "-c", "/dev/null", "-s", tag, "-o", "value", device)


def grub_copy(base, name, about=True):
    folder = base / name
    folder.mkdir(parents=True)
    (folder / "cfg").write_text("menuentry 'x' {}\n")
    if about:
        (folder / "info.json").write_text(json.dumps({"title": "Изменение", "time": "2026-12-20 10:00", "files": ["cfg"]}))


if os.geteuid() != 0:
    sys.exit("Нужен root")
work = Path(tempfile.mkdtemp(prefix="dno-cleanup-", dir="/var/tmp"))
image, point = work / "disk.img", work / "mnt"
point.mkdir()
with open(image, "wb") as handle:
    handle.truncate(400 * MIB)
loop = sh("losetup", "--show", "-fP", image)
try:
    sh("sfdisk", loop, input="label: gpt\nsize=100MiB, type=uefi\nsize=250MiB, type=linux\n")
    subprocess.run(["blockdev", "--rereadpt", loop])
    subprocess.run(["udevadm", "settle"], stderr=subprocess.DEVNULL)
    sh(os.environ.get("MKFS_FAT", "mkfs.fat"), "-F", "32", loop + "p1")
    sh("mkfs.ext4", "-q", "-F", loop + "p2")
    root = value(loop + "p2", "UUID")

    sh("mount", loop + "p1", point)
    dno = point / "EFI/DNO"
    (dno / "logs").mkdir(parents=True)
    host.write_json(str(dno / "recovery.json"), {"owner": host.RECOVERY_OWNER, "sha256": "a", "previous": "b" * 64})
    for name in ("recovery.efi", "recovery.conf", "recovery.efi.previous", "recovery.conf.previous", "job.json"):
        (dno / name).write_text(name)
    for name in ("20261220-100000-manual.log", "20261221-100000-job.log"):
        (dno / "logs" / name).write_text("журнал\n")
    sh("umount", point)

    sh("mount", loop + "p2", point)
    (point / "etc").mkdir()
    (point / "etc/os-release").write_text('PRETTY_NAME="МОС 12"\n')
    (point / "etc/fstab").write_text("UUID=%s / ext4 defaults 0 1\n" % root)
    backup = point / "boot/grub2/dno-backup"
    backup.mkdir(parents=True)
    (point / "boot/grub2/grub.cfg").write_text("menu\n")
    grub_copy(backup, "0001-20261220-100000")
    grub_copy(backup, "0002-20261221-100000", about=False)
    (backup / "заметка.txt").write_text("не копия")
    sh("umount", point)

    # Только этот образ: остальные разделы машины поиск систем не видит.
    nodes = host.lsblk_nodes
    host.lsblk_nodes = lambda: [n for n in nodes() if n["path"].startswith(loop)]
    host.agent_config = lambda: {"method": "recovery", "root": {}}
    host.lease_holder = lambda: ""
    profile_efi.ESP_MOUNT = work / "esp"
    profile_efi.session_log.update(name="20261222-100000-manual.log", written=0)
    cfg = {"esp": {"device": loop + "p1", "folder": "EFI/DNO", "partuuid": value(loop + "p1", "PARTUUID"),
                   "writable": True}}
    journal.record("Проверка очистки")

    kept = storage.storage(cfg, {"action": "kept"})
    assert not kept["esp_reason"] and not kept["grub_reason"], kept
    assert [(i["name"], i["current"]) for i in kept["logs"]] == [
        ("20261222-100000-manual.log", True), ("20261221-100000-job.log", False),
        ("20261220-100000-manual.log", False)], kept
    assert [(c["id"], c["title"], c["system"]) for c in kept["grub"]] == [
        ("0002-20261221-100000", "Неполная копия", root), ("0001-20261220-100000", "Изменение", root)], kept
    assert kept["grub"][0]["time"] == "2026-12-21 10:00" and kept["grub"][0]["name"] == "МОС 12"
    number = kept["previous"]["id"]

    # Чужой номер версии, журнал этого сеанса и гибернация: ничего не удаляется, причины названы.
    copies = [{"system": root, "id": c["id"]} for c in kept["grub"]]
    refused = storage.storage(cfg, {"action": "clean", "logs": [], "previous": "other-1", "grub": []})
    assert "сменилась" in refused["errors"][0] and refused["previous"], refused
    refused = storage.storage(cfg, {"action": "clean", "previous": number, "grub": [],
                                    "logs": ["20261222-100000-manual.log", "20261220-100000-manual.log"]})
    assert "ещё пишется" in refused["errors"][0] and len(refused["logs"]) == 3 and refused["previous"], refused
    seen = host.lsblk_nodes
    host.lsblk_nodes = lambda: seen() + [dict(seen()[0], fstype="swsuspend", type="part", path="/dev/none")]
    refused = storage.storage(cfg, {"action": "clean", "grub": copies})
    assert "гибернации" in refused["errors"][0] and len(refused["grub"]) == 2, refused
    host.lsblk_nodes = seen

    # Раздел EFI и система независимы: неизвестная система не мешает удалить журнал.
    done = storage.storage(cfg, {"action": "clean", "logs": ["20261220-100000-manual.log", "нет.log"], "previous": "",
                                 "grub": [{"system": "нет", "id": "0001-20261220-100000"}]})
    assert done["removed"] == {"logs": ["20261220-100000-manual.log"], "previous": False, "grub": []}, done
    assert len(done["errors"]) == 1 and "не найдена" in done["errors"][0], done
    done = storage.storage(cfg, {"action": "clean", "logs": ["20261221-100000-job.log"], "previous": number, "grub": copies})
    assert not done["errors"] and done["removed"]["previous"] and done["removed"]["grub"] == copies, done
    assert [i["name"] for i in done["logs"]] == ["20261222-100000-manual.log"] and not done["grub"], done
    assert done["previous"] is None

    sh("mount", "-o", "ro", loop + "p1", point)
    assert sorted(p.name for p in dno.iterdir()) == ["job.json", "logs", "recovery.conf", "recovery.efi", "recovery.json"]
    assert json.loads((dno / "recovery.json").read_text()) == {"owner": host.RECOVERY_OWNER, "sha256": "a"}
    text = (dno / "logs/20261222-100000-manual.log").read_text()
    assert "Проверка очистки" in text and "Очистка: удалены журналы сеансов (1)" in text, text
    sh("umount", point)
    sh("mount", "-o", "ro", loop + "p2", point)
    # Чужой файл рядом с копиями остаётся, меню системы не тронуто.
    assert [p.name for p in backup.iterdir()] == ["заметка.txt"]
    assert (point / "boot/grub2/grub.cfg").read_text() == "menu\n"
    sh("umount", point)
    assert not [line for line in Path("/proc/self/mountinfo").read_text().splitlines() if loop in line]
    print("DNO Recovery cleanup on loop OK")
finally:
    subprocess.run(["umount", str(point)], stderr=subprocess.DEVNULL)
    subprocess.run(["losetup", "-d", loop])
    image.unlink()
    subprocess.run(["rm", "-rf", "--one-file-system", str(work)])
