#!/bin/bash
set -euo pipefail
cd "${1:?}/root"
# GPT и ESP на съёмном носителе. sgdisk получает только обычный файл в каталоге сборки.
truncate -s 0 recovery.img
truncate -s 128M recovery.img
chroot . sgdisk -n 1:2048:260095 -t 1:ef00 /recovery.img
chroot . mformat -i /recovery.img@@1048576 -T 258048 -H 2048 -F ::
chroot . mmd -i /recovery.img@@1048576 ::EFI ::EFI/BOOT
chroot . mcopy -i /recovery.img@@1048576 /recovery.efi ::EFI/BOOT/BOOTX64.EFI
if [[ -n ${DNO_RECOVERY_CONF:-} ]]; then
    cp "$DNO_RECOVERY_CONF" recovery.conf
    chroot . mcopy -i /recovery.img@@1048576 /recovery.conf ::EFI/BOOT/recovery.conf
fi
sha256sum recovery.{efi,img,pub} packages.lock >SHA256SUMS
cat SHA256SUMS
