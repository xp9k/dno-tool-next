"""Задание DNO Recovery на loop-образе: ядро собирает задание по разметке «в системе» (раздел подключён),
Recovery выполняет его настоящим part_apply после отключения. Только образ в /tmp, запуск от root:

    PYTHONPATH=recovery/app:core/hosts/clone:. python3 -B recovery/checks/check_job_loop.py
"""

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

import importlib.util
import types

# Скрипт хоста, который видит loop-образы (обычный анализ их пропускает): только в этой проверке.
spec = importlib.util.find_spec("remote_clone")
source = Path(spec.origin).read_text(encoding="utf-8")
assert '("zram", "loop", "ram", "fd", "sr")' in source
host = types.ModuleType("remote_clone")
host.__file__ = spec.origin
exec(compile(source.replace('("zram", "loop", "ram", "fd", "sr")', '("zram", "ram", "fd", "sr")'), spec.origin,
             "exec"), host.__dict__)
sys.modules["remote_clone"] = host

from core.hosts.partitions import model  # noqa: E402

import job_runner  # noqa: E402

MIB = 1024 * 1024


def sh(*args, **kwargs):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, universal_newlines=True, **kwargs).stdout.strip()


if os.geteuid() != 0:
    sys.exit("Нужен root")
work = Path(tempfile.mkdtemp(prefix="dno-job-"))
image = work / "disk.img"
with open(image, "wb") as handle:
    handle.truncate(2560 * MIB)
loop = sh("losetup", "--show", "-fP", str(image))
point = work / "mnt"
point.mkdir()
try:
    sh("sfdisk", loop, input="label: gpt\nsize=1GiB, type=linux\nsize=1GiB, type=linux\n")
    subprocess.run(["blockdev", "--rereadpt", loop])
    subprocess.run(["udevadm", "settle"], stderr=subprocess.DEVNULL)
    sh("mkfs.ext4", "-q", "-F", "-L", "first", loop + "p1")
    sh("mkfs.ext4", "-q", "-F", "-L", "second", loop + "p2")
    lsblk = host.lsblk_nodes
    host.lsblk_nodes = lambda: [dict(n, type="disk") if n["path"] == loop else n for n in lsblk()]
    sh("mount", loop + "p1", str(point))
    (point / "keep.txt").write_text("данные")
    # «В системе»: первый раздел подключён, уменьшение ext4 на лету невозможно.
    system = host.inspect()
    disk = next(d for d in system["disks"] if d["path"] == loop)
    first = disk["partitions"][0]
    ops = [{"op": "resize", "part": first["key"], "start": first["start"], "size": 600 * MIB},
           {"op": "label", "part": disk["partitions"][1]["key"], "label": "renamed"}]
    online = model.simulate(system, ops)
    offline = model.simulate(system, ops, offline=True)
    print("в системе:", online["ok"], [o["error"] for o in online["operations"]])
    assert offline["ok"], offline["operations"]
    touched = model.touched_disks(system, ops)
    job = {"id": "loop1", "ops": ops, "texts": [s["text"] for s in offline["steps"]], "esp": "",
           "fingerprint": model.offline_fingerprint(system, touched), "disks": model.job_disks(system, touched),
           "host": "loop"}
    # «Recovery»: ничего не подключено.
    sh("umount", str(point))
    esp = work / "esp"
    esp.mkdir()
    job_runner.esp_access = lambda cfg, action, write=True: action(esp)
    ok = job_runner.run({"job": job, "esp": {}})
    print((esp / "job.log").read_text())
    result = json.loads((esp / "job.result.json").read_text())
    assert ok and result["state"] == "done", result
    after = next(d for d in host.inspect()["disks"] if d["path"] == loop)
    assert after["partitions"][0]["size"] == 600 * MIB and after["partitions"][1]["label"] == "renamed", after
    sh("mount", loop + "p1", str(point))
    assert (point / "keep.txt").read_text() == "данные"
    sh("umount", str(point))
    # Разметка изменилась после планирования: задание не выполняется.
    assert not job_runner.run({"job": job, "esp": {}})
    assert "изменилась" in json.loads((esp / "job.result.json").read_text())["error"]
    # Шаги, которые опираются на предыдущие: один раздел несколько раз подряд, место соседа, новый раздел.
    sh("mount", loop + "p2", str(point))
    (point / "second.txt").write_text("сосед")
    sh("umount", str(point))
    system = host.inspect()
    first, second = next(d for d in system["disks"] if d["path"] == loop)["partitions"]
    end = second["start"] + second["size"]
    ops = [{"op": "resize", "part": second["key"], "start": second["start"], "size": 800 * MIB},
           {"op": "resize", "part": second["key"], "start": end - 700 * MIB, "size": 700 * MIB},
           {"op": "resize", "part": first["key"], "start": first["start"], "size": end - 700 * MIB - first["start"]},
           {"op": "create", "id": "a", "disk": loop, "start": end, "size": 400 * MIB, "fstype": "ext4"},
           {"op": "format", "part": "new:a", "fstype": "ext3", "label": "third"},
           {"op": "resize", "part": "new:a", "start": end, "size": 300 * MIB}]
    planned = model.simulate(system, ops, offline=True)
    assert planned["ok"], planned["operations"]
    chain = {"id": "loop2", "ops": ops, "texts": [s["text"] for s in planned["steps"]], "esp": "",
             "fingerprint": model.offline_fingerprint(system, {loop}), "disks": model.job_disks(system, {loop}),
             "host": "loop"}
    ok = job_runner.run({"job": chain, "esp": {}})
    print((esp / "job.log").read_text())
    assert ok, json.loads((esp / "job.result.json").read_text())
    parts = next(d for d in host.inspect()["disks"] if d["path"] == loop)["partitions"]
    assert [p["size"] for p in parts] == [end - 700 * MIB - first["start"], 700 * MIB, 300 * MIB], parts
    assert parts[2]["fstype"] == "ext3" and parts[2]["label"] == "third", parts
    for number, name, text in ((1, "keep.txt", "данные"), (2, "second.txt", "сосед")):
        sh("mount", loop + "p%d" % number, str(point))
        assert (point / name).read_text() == text
        sh("umount", str(point))
    print("DNO Recovery job on loop OK")
finally:
    subprocess.run(["umount", str(point)], stderr=subprocess.DEVNULL)
    subprocess.run(["losetup", "-d", loop])
    image.unlink()
