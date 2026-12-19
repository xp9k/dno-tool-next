#!/bin/bash
set -eu
cd "${1:?}/root"
cp usr/share/OVMF/OVMF_VARS_4M.fd vars.fd
truncate -s 1G test.raw
timeout -k 5 65 chroot . qemu-system-x86_64 -machine q35 -m 2048 -smp 2 -display none -serial file:/serial.log \
 -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
 -drive if=pflash,format=raw,file=/vars.fd -drive file=/recovery.img,format=raw,snapshot=on \
 -drive file=/test.raw,id=temp,format=raw,if=none,snapshot=on -device virtio-blk-pci,drive=temp,serial=DNO-EMPTY-TEST -netdev user,id=lan -device virtio-net-pci,netdev=lan,romfile= -no-reboot || test $? = 124
tail -30 serial.log
grep -q "${2:-DNO Recovery ready}" serial.log
if [[ $# == 1 ]]; then
    grep -q "DNO graphics " serial.log
    test "$(grep -c 'DNO Recovery ready' serial.log)" = 1
fi
