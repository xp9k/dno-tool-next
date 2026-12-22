"""Меню GRUB на loop-образе с настоящим деревом МОС: поиск системы, пересборка меню, точечные правки, копии и
откат. Образцом служит grub2-mkconfig самой системы, запущенный в её корне. Диски машины не трогаются, образ - в
/var/tmp, запуск от root (WSL dno-build):

    PYTHONPATH=recovery/app:core/hosts/clone:. python3 -B recovery/checks/check_grub_loop.py <дерево> [ext4|btrfs]

Дерево - корень контейнера ROSA с пакетами grub2 grub2-efi os-prober btrfs-progs dosfstools locales-ru gettext
(podman run --name ... dnf install, затем podman export).
"""

import copy
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import remote_clone as host
from core.hosts.partitions import grub

MIB = 1024 * 1024
TREE = Path(sys.argv[1]).resolve()
KINDS = sys.argv[2:] or ["ext4", "btrfs"]
OLD, NEW = "6.6.47-generic-2mos-x86_64", "6.12.115-generic-1mos-x86_64"


def sh(*args, **kwargs):
    return subprocess.run([str(a) for a in args], check=True, stdout=subprocess.PIPE, universal_newlines=True,
                          **kwargs).stdout.strip()


def tree_tool(name, *args):
    """Программа дерева со своими библиотеками: mkfs.btrfs на стенде нет."""
    path = next(TREE / d / name for d in ("usr/sbin", "sbin", "usr/bin") if (TREE / d / name).is_file())
    libs = ":".join(str(TREE / d) for d in ("lib64", "usr/lib64"))
    return sh(TREE / "lib64/ld-linux-x86-64.so.2", "--library-path", libs, path, *args)


def uuid(device):
    return sh("blkid", "-c", "/dev/null", "-s", "UUID", "-o", "value", device)


def kernel(top, version, initrd=True):
    (top / "boot" / ("vmlinuz-" + version)).write_bytes(b"kernel")
    if initrd:
        (top / "boot" / ("initrd-%s.img" % version)).write_bytes(b"initrd")


def leftovers(work):
    return [line for line in Path("/proc/self/mountinfo").read_text().splitlines() if str(work) in line]


SYSTEM = r'''
set -e
mount --make-rprivate /
for d in dev sys; do mount --rbind /$d "$1/$d"; done
mount -t proc proc "$1/proc"; mount -t tmpfs tmpfs "$1/run"
printf '#!/bin/sh\necho "-2 %s partition"\n' "$2" > "$1/run/swapon"; chmod 755 "$1/run/swapon"
s="$1/sbin/swapon"; mount --bind "$1/run/swapon" "$s"
exec env -i PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root LANG=ru_RU.UTF-8 chroot "$1" sh -c "$3"
'''


class Machine:
    """Образ диска: ESP, подкачка, /boot (у ext4) и корень с деревом МОС."""

    def __init__(self, work, kind):
        self.work, self.kind = work, kind
        image = work / "disk.img"
        with open(image, "wb") as handle:
            handle.truncate(3500 * MIB)
        self.top = work / "top"
        self.top.mkdir()
        self.loop = sh("losetup", "--show", "-fP", image)
        try:
            self.fill()
        except BaseException:
            self.close()
            raise

    def fill(self):
        kind = self.kind
        sh("sfdisk", self.loop, input="label: gpt\nsize=64MiB, type=uefi\nsize=64MiB, type=swap\n"
                                      "size=256MiB, type=linux\ntype=linux\n")
        sh("partx", "-u", self.loop)
        self.esp, self.swap, self.boot, self.root = (self.loop + "p%d" % n for n in range(1, 5))
        tree_tool("mkfs.vfat", self.esp)
        sh("mkswap", self.swap)
        sh("mkfs.ext4", "-q", "-F", self.boot)
        if kind == "btrfs":
            tree_tool("mkfs.btrfs", "-q", "-f", self.root)
            sh("mount", self.root, self.top)
            tree_tool("btrfs", "subvolume", "create", self.top / "root")
            sh("umount", self.top)
        else:
            sh("mkfs.ext4", "-q", "-F", self.root)
        subprocess.run(["udevadm", "settle"], stderr=subprocess.DEVNULL)
        with self as top:
            sh("cp", "-a", str(TREE) + "/.", top)
            for name in ("dev", "proc", "sys", "run", "tmp"):
                (top / name).mkdir(exist_ok=True)
            fstab = ["UUID=%s / %s %s 0 1" % (uuid(self.root), kind, "subvol=root" if kind == "btrfs" else "defaults"),
                     "UUID=%s /boot/efi vfat defaults 0 2" % uuid(self.esp),
                     "UUID=%s none swap sw 0 0" % uuid(self.swap)]
            if kind == "ext4":
                fstab.append("UUID=%s /boot ext4 defaults 0 2" % uuid(self.boot))
            (top / "etc/fstab").write_text("\n".join(fstab) + "\n")
            (top / "etc/locale.conf").write_text("LANG=ru_RU.UTF-8\n")
            (top / "etc/hostname").write_text("grub-test\n")
            for version in (OLD, NEW):
                kernel(top, version)
        self.system("grub2-mkconfig -o /boot/grub2/grub.cfg")

    def __enter__(self):
        sh("mount", *(["-o", "subvol=root"] if self.kind == "btrfs" else []), self.root, self.top)
        if self.kind == "ext4":
            (self.top / "boot").mkdir(exist_ok=True)
            sh("mount", self.boot, self.top / "boot")
        return self.top

    def __exit__(self, *exc):
        os.sync()
        if self.kind == "ext4":
            sh("umount", self.top / "boot")
        sh("umount", self.top)

    def system(self, command):
        """Команда «в работающей системе»: её корень, её язык, включённая подкачка."""
        with self as top:
            return sh("unshare", "--mount", "bash", "-c", SYSTEM, "bash", top, self.swap, command)

    def text(self, path):
        with self as top:
            return (top / path).read_text(encoding="utf-8")

    def close(self):
        subprocess.run(["umount", "-R", str(self.top)], stderr=subprocess.DEVNULL)
        subprocess.run(["losetup", "-d", self.loop])


def check(kind, work):
    machine = Machine(work, kind)
    try:
        run(machine, kind, work)
    finally:
        machine.close()


def run(machine, kind, work):
    original = machine.text("boot/grub2/grub.cfg")
    print("--- %s: меню системы, %d строк" % (kind, original.count("\n")))
    lsblk = host.lsblk_nodes
    host.lsblk_nodes = lambda: [n for n in lsblk() if n["path"].startswith(machine.loop + "p")]
    host.RUN_DIR = str(work / "run")
    host.AGENT_SYSROOT = str(work / "sysroot")
    host.AGENT_MARK, host.AGENT_CONFIG = str(work / "mark.json"), str(work / "agent.json")
    host.write_json(host.AGENT_MARK, {"method": "recovery"})
    host.write_json(host.AGENT_CONFIG, {"method": "recovery"})

    found = host.grub_systems()
    assert len(found["systems"]) == 1, found
    system = found["systems"][0]
    print(system)
    assert system["uuid"] == uuid(machine.root) and system["subvol"] == ("root" if kind == "btrfs" else "")
    assert not system["reason"] and "grub-test" in system["name"]
    root = {key: system[key] for key in ("uuid", "fstype", "subvol")}

    info = host.grub_read(root)
    now = grub.state(info)
    print("пункты:", *("  %s = %s" % (e["ref"], " > ".join(e["path"])) for e in now["entries"]), sep="\n")
    print({k: now[k] for k in ("default", "style", "timeout", "params", "next", "locked", "saved", "remembers")})
    assert now["saved"] and now["timeout"] == 4 and now["style"] == "menu" and not now["general"]
    assert now["params"] == ["splash=silent", "logo.nologo", "quiet"]
    assert info["env_writable"] == (kind == "ext4") and ("next" in now["locked"]) == (kind == "btrfs")
    assert any("resume=UUID=" in a for a in now["entries"][0]["args"]), "образец без resume="

    # Пересборка из Recovery даёт то же меню байт в байт: язык, resume= и подтом - системы, а не Recovery.
    started = time.time()
    made = host.grub_generate(root)
    print("пересборка: %.1f с" % (time.time() - started), made["log"][-3:])
    if made["text"] != original:
        (work / "a.cfg").write_text(original)
        (work / "b.cfg").write_text(made["text"])
        subprocess.run(["diff", work / "a.cfg", work / "b.cfg"])
        raise AssertionError("пересобранное меню отличается от меню системы")
    nothing = {"errors": [], "warnings": []}
    assert grub.verify(info, {"cfg": made["text"]}) == nothing
    assert grub.compare(info, {"cfg": made["text"]}) == {"lines": [], "warnings": []}

    # Точечные правки: на диске и после пересборки самой системой - одно и то же.
    want = grub.desired(now)
    older = next(e for e in now["entries"] if OLD in e["kernel"])
    want.update(default=older["ref"], timeout=15, style="countdown",
                params=["splash=silent", "logo.nologo", "nomodeset", "console=ttyS0,115200n8"])
    plan = grub.plan(info, want)
    print(plan["lines"], plan["warnings"])
    assert plan["ok"], plan["errors"]
    done = host.grub_write(root, plan["files"], info["files"], "Проверка")
    assert sorted(done["files"]) == ["cfg", "defaults", "env"], done
    after = host.grub_read(root)
    state = grub.state(after)
    assert (state["default"], state["timeout"], state["style"]) == (older["ref"], 15, "countdown")
    linux = [e for e in state["entries"] if e["section"] == grub.LINUX_SECTION]
    assert linux and all("nomodeset" in e["args"] and "quiet" not in e["args"] for e in linux)
    machine.system("grub2-mkconfig -o /boot/grub2/grub.cfg")
    again = host.grub_read(root)
    difference = grub.compare(after, again["files"])
    assert difference == {"lines": [], "warnings": []}, difference
    assert grub.state(again)["default"] == older["ref"]
    assert machine.system("grub2-editenv list").strip() == "saved_entry=" + older["ref"]

    # Загрузка один раз: только там, где GRUB сам сбросит отметку.
    want = grub.desired(grub.state(again))
    want.update(next=now["entries"][0]["ref"], next_set=True)
    plan = grub.plan(again, want)
    assert plan["ok"] == (kind == "ext4"), plan
    if plan["ok"]:
        assert list(plan["files"]) == ["env"]
        host.grub_write(root, plan["files"], again["files"], "Один раз")
        assert "next_entry=" + now["entries"][0]["ref"] in machine.system("grub2-editenv list")
        # Пункт подменю: grub.cfg получает export boot_once, пересборка из консоли его сохраняет.
        again = host.grub_read(root)
        plan = grub.plan(again, dict(grub.desired(grub.state(again)), next=older["ref"], next_set=True))
        assert plan["ok"] and list(plan["files"]) == ["cfg", "env"] and not plan["warnings"], plan
        host.grub_write(root, plan["files"], again["files"], "Один раз из подменю")
        made = host.grub_generate(root)["text"]
        assert grub.keep_once(plan["files"]["cfg"], made) == plan["files"]["cfg"] != made

    # Сбой посреди записи возвращает все файлы, лишней копии не остаётся.
    before = host.grub_read(root)
    want = grub.desired(grub.state(before))
    want.update(timeout=33, default=now["entries"][0]["ref"], params=["quiet"])
    plan = grub.plan(before, want)
    put, broken = host.grub_put, []

    def fail(path, data):
        if path.endswith("/grub.cfg") and not broken:
            broken.append(path)
            raise OSError("диск не записывает")
        put(path, data)

    host.grub_put = fail
    try:
        host.grub_write(root, plan["files"], before["files"], "Сбой")
        raise AssertionError("сбой записи не замечен")
    except OSError:
        pass
    finally:
        host.grub_put = put
    restored = host.grub_read(root)
    assert restored == before and broken, "после сбоя настройки другие"

    # Меню с ошибкой и устаревший план не записываются.
    for files, seen, reason in (({"cfg": before["files"]["cfg"] + "\nmenuentry 'x' {\n"}, before["files"], "ошибка"),
                                (plan["files"], info["files"], "изменились")):
        try:
            host.grub_write(root, files, seen, "Нельзя")
            raise AssertionError("записано: " + reason)
        except host.OpError as error:
            assert reason in str(error), error
    assert host.grub_read(root) == before

    # Первая копия возвращает исходные настройки; файл, которого не было, снова исчезает.
    first = before["copies"][-1]
    assert first["title"] == "Проверка"
    files = host.grub_copy(root, first["id"])
    for name, text in info["files"].items():
        assert files[name] == text, (name, files[name], text)
    assert grub.verify(before, files) == nothing, grub.verify(before, files)
    print("возврат копии:", grub.compare(before, files))
    host.grub_write(root, files, before["files"], "Возврат")
    assert host.grub_read(root)["files"] == info["files"]

    # Новое ядро появляется в меню, ядро без initrd проверку не проходит.
    with machine as top:
        kernel(top, "6.18.2-generic-1mos-x86_64")
    fresh = host.grub_read(root)
    made = host.grub_generate(root)
    difference = grub.compare(fresh, {"cfg": made["text"]})
    print("новое ядро:", difference)
    assert any("6.18.2" in line for line in difference["lines"])
    assert grub.verify(fresh, {"cfg": made["text"]}) == nothing
    with machine as top:
        kernel(top, "6.19.0-generic-1mos-x86_64", initrd=False)
    made = host.grub_generate(root)
    problems = grub.verify(host.grub_read(root), {"cfg": made["text"]})
    print("без initrd:", problems)
    # Новейшее ядро - пункт по умолчанию, поэтому такое меню записывать нельзя.
    assert "корень /dev/" in problems["errors"][0] and "корень /dev/" in problems["warnings"][0]

    # Файла grubenv не было: запись создаёт его, возврат копии убирает.
    with machine as top:
        (top / "boot/grub2/grubenv").unlink()
    bare = host.grub_read(root)
    want = dict(grub.desired(grub.state(bare)), default=older["ref"])
    host.grub_write(root, grub.plan(bare, want)["files"], bare["files"], "Без grubenv")
    assert machine.system("grub2-editenv list").strip() == "saved_entry=" + older["ref"]
    current = host.grub_read(root)
    files = host.grub_copy(root, current["copies"][0]["id"])
    assert bare["files"]["env"] is None and files == bare["files"]
    host.grub_write(root, files, current["files"], "Возврат")
    assert host.grub_read(root)["files"] == bare["files"]

    # Устаревший GRUB_HIDDEN_TIMEOUT и параметр в обеих переменных: пересборка системой сохраняет правки консоли.
    with machine as top:
        for version in ("6.18.2", "6.19.0"):
            for path in (top / "boot").glob("*-%s-*" % version):
                path.unlink()
        text = "".join(line + "\n" for line in (top / "etc/default/grub").read_text().splitlines()
                       if not line.startswith(("GRUB_TIMEOUT", "GRUB_HIDDEN", "GRUB_CMDLINE_LINUX=")))
        (top / "etc/default/grub").write_text(
            text + 'GRUB_TIMEOUT=0\nGRUB_HIDDEN_TIMEOUT=3\nGRUB_CMDLINE_LINUX="rhgb quiet"\n')
    machine.system("grub2-mkconfig -o /boot/grub2/grub.cfg")
    current = host.grub_read(root)
    now = grub.state(current)
    assert (now["style"], now["timeout"]) == ("countdown", 3) and now["params"].count("quiet") == 1, now
    want = dict(grub.desired(now), timeout=8, params=[p for p in now["params"] if p != "quiet"] + ["debug"])
    plan = grub.plan(current, want)
    assert plan["ok"], plan["errors"]
    host.grub_write(root, plan["files"], current["files"], "Время")
    after = host.grub_read(root)
    machine.system("grub2-mkconfig -o /boot/grub2/grub.cfg")
    again = host.grub_read(root)
    assert grub.compare(after, again["files"]) == {"lines": [], "warnings": []}, grub.compare(after, again["files"])
    assert (grub.state(again)["style"], grub.state(again)["timeout"]) == ("countdown", 8)

    # Копий не больше предела, чужих точек подключения не остаётся.
    for number in range(host.GRUB_BACKUPS + 2):
        current = host.grub_read(root)
        want = dict(grub.desired(grub.state(current)), timeout=20 + number)
        host.grub_write(root, grub.plan(current, want)["files"], current["files"], "Время %d" % number)
    copies = host.grub_read(root)["copies"]
    assert len(copies) == host.GRUB_BACKUPS and copies[0]["title"] == "Время %d" % (host.GRUB_BACKUPS + 1), copies
    with machine as top:
        mode = (top / "boot/grub2/grub.cfg").stat().st_mode & 0o777
        assert mode == 0o444 or mode == 0o600 or mode == 0o644, oct(mode)
        assert not list(top.rglob("boot/**/*.dno-new"))
    host.lsblk_nodes = lambda: [dict(n, fstype="swsuspend") if n["path"] == machine.swap else n for n in lsblk()
                                if n["path"].startswith(machine.loop + "p")]
    try:
        host.grub_write(root, {"env": grub.env_set(None, {"a": "b"})}, host.grub_read(root)["files"], "Сон")
        raise AssertionError("записано на диск системы в гибернации")
    except host.OpError as error:
        assert "гибернации" in str(error)
    host.lsblk_nodes = lsblk
    assert not leftovers(work), leftovers(work)
    print("--- %s: проверено" % kind)


if os.geteuid() != 0:
    sys.exit("Нужен root")
for item in KINDS:
    folder = Path(tempfile.mkdtemp(prefix="dno-grub-check-", dir="/var/tmp"))
    try:
        check(item, folder)
    finally:
        if not leftovers(folder):
            shutil.rmtree(folder)
