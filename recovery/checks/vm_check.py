"""Выполняется только в тестовом initramfs на пустом временном диске QEMU."""

import base64
import io
import json
import os
import subprocess
import sys
from pathlib import Path

import agent
import remote_clone as host
from core.hosts.partitions import model

assert Path("/sys/class/dmi/id/sys_vendor").read_text().strip() == "QEMU"
assert Path("/sys/block/vda/serial").read_text().strip() == "DNO-EMPTY-TEST"
usb = agent.boot_request()
assert usb.get("public_key_cert") and not usb.get("automatic"), "Нет данных ядра на USB"
agent.tls_context(usb["public_key_cert"])
agent.tls_context(usb["public_key_cert"], listen=True)
print("DNO Recovery USB profile OK", flush=True)
agent.network("eth0", {})
print("DHCP", host.run(["ip", "-4", "-br", "address"]).stdout, flush=True)
cfg = dict(address="10.0.2.77", prefix=24, gateway="10.0.2.2", dns=["10.0.2.3"],
           via="10.0.2.2", peer="192.0.2.5")
agent.network("eth0", cfg)
assert host.recovery_network("192.0.2.5")["address"] == "10.0.2.77"
assert host.recovery_network("192.0.2.5")["dns"] == cfg["dns"]
print("STATIC", host.run(["ip", "route", "get", "192.0.2.5"]).stdout, flush=True)
data = host.inspect()
assert any(d["path"] == "/dev/vda" and d["table"] == "none" for d in data["disks"])
plan = model.simulate(data, [
    dict(op="table", label="gpt", disk="/dev/vda"),
    dict(op="create", id="a", disk="/dev/vda", start=model.MIB, size=256 * model.MIB, fstype="ext4"),
])
assert plan["ok"], plan["operations"]
print(host.part_apply(dict(op="test", steps=plan["steps"])), flush=True)
assert any(n["path"] == "/dev/vda1" and n["fstype"] == "ext4" for n in host.lsblk_nodes())
# Передача резервной копии штатными процессами tar и zstd на временном диске.
class Wire(io.BytesIO):
    sendall = io.BytesIO.write

    def shutdown(self, _how):
        pass


payload = os.urandom(600000)
point = Path("/run/image-test")
point.mkdir()
host.run(["mount", "/dev/vda1", str(point)])
(point / "sample").write_bytes(payload)
host.run(["umount", str(point)])
agent.execute(["lease", "backup", "300"])
stream_args = dict(op="backup", method="ro-mount", key="part", device="/dev/vda1",
                   fstype="ext4", compression="zstd", format="tar", used=len(payload))
encoded = base64.b64encode(json.dumps(stream_args).encode()).decode()
wire = Wire()
sent = agent.image_stream(["send", encoded], wire, None)
assert sent["code"] == 0, sent
wire.seek(0)
assert json.loads(wire.readline())["stream"]
blocks = io.BytesIO()
while header := wire.read(4):
    blocks.write(header)
    if header == bytes(4):
        break
    wire.read(int.from_bytes(wire.read(4), "big"))
    blocks.write(wire.read(int.from_bytes(header, "big")))
blocks.seek(0)
host.run(["mkfs.ext4", "-F", "/dev/vda1"])
received = agent.image_stream(["receive", encoded], Wire(), blocks)
assert received["code"] == 0, received
agent.execute(["cleanup", "backup"])
agent.execute(["unlease", "backup"])
host.run(["mount", "/dev/vda1", str(point)])
assert (point / "sample").read_bytes() == payload
host.run(["umount", str(point)])
print("DNO Recovery image OK", flush=True)
assert host.efi_inspect()["writable"]
host.run(["sgdisk", "-n", "2:600000:1400000", "-t", "2:ef00", "/dev/vda"])
host.run(["partprobe", "/dev/vda"])
host.run(["udevadm", "settle"])
host.run(["mkfs.vfat", "-F", "32", "/dev/vda2"])
Path("/boot/efi").mkdir(parents=True)
Path("/run/usb").mkdir()
host.run(["mount", "/dev/vda2", "/boot/efi"])
host.run(["mount", "-o", "ro", "/dev/sda1", "/run/usb"])
uki = Path("/run/usb/EFI/BOOT/BOOTX64.EFI")
params = dict(action="install", op="vm", size=uki.stat().st_size, sha256=host.recovery_digest(uki), peer=cfg["peer"])
params.update(public_key_cert=usb["public_key_cert"], port=usb["port"])
order = host.efi_order()
for _ in range(2):
    with uki.open("r", encoding="ascii") as sys.stdin:
        print(host.recovery(params))
    assert host.efi_order() == order
print(host.recovery(dict(action="status")))
conf = Path("/boot/efi/EFI/DNO/recovery.conf")
profile = agent.load_profile(conf, True)
assert profile["public_key_cert"] == usb["public_key_cert"] and profile["peer"] == cfg["peer"]
assert not profile.get("automatic")
saved = profile["network"]
assert not saved["dhcp"] and saved["address"] == cfg["address"]
assert saved["gateway"] == cfg["gateway"] and saved["prefix"] == cfg["prefix"]
assert saved["dns"] == cfg["dns"] and saved["via"] == cfg["via"]
print("DNO Recovery static profile OK")
# OVMF без хранилища SecureBoot. Перезагрузку заменяет чтение одноразового профиля.
read_variable = host.efi_var
host.efi_var = lambda name, *args: b"\0" if name == "SecureBoot" else read_variable(name, *args)
host.reboot_host = lambda: None
host.recovery(dict(params, action="boot", port=49001))
assert host.efi_var("BootNext")
request = agent.load_profile(conf, True)
assert request["network"] == saved and request["automatic"] and request["port"] == 49001
assert not agent.load_profile(conf, True).get("automatic")
assert not (conf.parent / "once.json").exists() and not (conf.parent / "network.json").exists()
host.efi_bootmgr(["-N"])
print("DNO Recovery BootNext OK")
# Задание: запись на ESP скриптом хоста, вид загрузки job, выполнение на временном диске без
# перезагрузки (её заменяет чтение профиля), итог и журнал на ESP. Раздел EFI Recovery задание не меняет.
esp_uuid = next(n["partuuid"] for n in host.lsblk_nodes() if n["path"] == "/dev/vda2")
fresh = host.inspect()
assert not model.simulate(fresh, [dict(op="label", part="/dev/vda2", label="X")], offline=True,
                          locked=[esp_uuid])["ok"]
ops = [dict(op="label", part="/dev/vda1", label="dnojob")]
checked = model.simulate(fresh, ops, offline=True, locked=[esp_uuid])
assert checked["ok"], checked["operations"]
touched = model.touched_disks(fresh, ops)
job = dict(id="vmjob", version=1, ops=ops, total=1, texts=[s["text"] for s in checked["steps"]], esp=esp_uuid,
           fingerprint=model.offline_fingerprint(fresh, touched), disks=model.job_disks(fresh, touched), host="vm",
           created=0, lease_ttl=600)
host.recovery(dict(params, action="job", port=49001, job=job))
assert host.efi_var("BootNext") and (conf.parent / "job.json").exists()
loaded = agent.load_profile(conf, True)
assert loaded["boot"] == "job" and loaded["job"]["id"] == "vmjob" and (conf.parent / "job.running.json").exists()
host.efi_bootmgr(["-N"])
host.run(["umount", "/boot/efi"])
loaded["esp"] = dict(device="/dev/vda2", folder="EFI/DNO", partuuid=esp_uuid, writable=True)
import job_runner  # noqa: E402 - модуль задания тянет журнал консоли

assert job_runner.run(loaded), job_runner.public()
assert any(n["path"] == "/dev/vda1" and n["label"] == "dnojob" for n in host.lsblk_nodes())
host.run(["mount", "/dev/vda2", "/boot/efi"])
files = host.recovery_job_files("job_result", str(conf.parent), {"job": "vmjob"})
assert files["result"]["state"] == "done" and "Задание выполнено" in files["log"], files
assert sorted(host.recovery_job_files("job_clear", str(conf.parent), {"job": "vmjob"})["removed"]) == [
    "job.log", "job.result.json", "job.running.json"]
print("DNO Recovery job OK", flush=True)
print(host.recovery(dict(action="rollback")))
assert agent.load_profile(conf, True)["port"] == usb["port"]
print(host.recovery(dict(action="remove")))
assert not conf.exists()
assert host.efi_order() == order
print("DNO Recovery disk OK", flush=True)
subprocess.run(["poweroff", "-f"], check=True)
