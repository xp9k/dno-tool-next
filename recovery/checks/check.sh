#!/bin/bash
# Только копия корня сборки, продуктивный образ не содержит теста.
set -euo pipefail
b=${1:?}
chroot "$b/root/ram" /usr/bin/python3 -B - < recovery/checks/check_console.py
chroot "$b/root/ram" /usr/bin/python3 -B - < recovery/checks/check_graphics.py
testdir=$(mktemp -d "$b/check.XXXXXXXX")
mkdir "$testdir/root"
cp -a "$b/root/config" "$b/root/packages.lock" "$testdir/root/"
cp -al "$b/root"/{bin,sbin,usr,dev,lib,lib64,etc,kernel} "$testdir/root/"
mkdir -p "$testdir/root"/{proc,tmp,run,var/tmp}
cp -a "$b/root/ram" "$testdir/root/"
if [[ -n ${2:-} ]]; then
    test -f "$2"
    cp recovery/checks/vm_live.py "$testdir/root/ram/vm_check.py"
    touch "$testdir/root/mos.iso"
    bash recovery/builder/build.sh "$testdir"
    unshare --mount --propagation private bash -ec '
        mount --bind -o ro "$2" "$1/root/mos.iso"
        cd "$1/root"
        cp usr/share/OVMF/OVMF_VARS_4M.fd vars.fd
        timeout -k 5 175 chroot . qemu-system-x86_64 -machine q35 -cpu max -m 9216 -smp 2 -display none -serial file:/serial.log \
          -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
          -drive if=pflash,format=raw,file=/vars.fd -drive file=/recovery.img,format=raw,snapshot=on,if=none,id=boot -device ide-hd,drive=boot,bootindex=1 \
          -cdrom /mos.iso -nic none -no-reboot || true
        tail -18 serial.log
        grep -m1 "DNO Recovery init" serial.log
        grep -m1 "MOS.*dracut" serial.log
        grep -m1 "DNO LiveOS copied" serial.log
        ! grep -q "dracut: FATAL" serial.log
    ' bash "$testdir" "$2"
    exit
fi
if [[ -z ${DNO_RECOVERY_CONF:-} ]]; then
    python3 -m recovery.builder.build_keys --test-profile "$testdir/recovery.conf"
    export DNO_RECOVERY_CONF="$testdir/recovery.conf"
fi
cp recovery/checks/vm_check.py "$testdir/root/ram/"
bash recovery/builder/build.sh "$testdir"
bash recovery/checks/smoke.sh "$testdir" 'DNO Recovery disk OK'
