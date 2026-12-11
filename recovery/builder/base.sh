#!/bin/bash
set -euo pipefail
source recovery/config/system.env
base=${1:?}
mkdir "$base/root"
cp -r recovery/config "$base/root/"
cp recovery/builder/assemble.sh "$base/root/"
cd "$base"
cd root
mkdir -p usr/{bin,sbin,lib} dev proc sys run tmp etc
mkdir -p bin sbin lib
mknod dev/null c 1 3
for file in ../deb/*.deb; do dpkg-deb -x "$file" .; done
test -e "boot/vmlinuz-$KERNEL"

chroot . /usr/bin/bash /assemble.sh
