#!/bin/bash
# Упаковка одноразовой копии базовой системы. Каталог кэша здесь не меняется.
set -euo pipefail
source recovery/config/system.env
b=${1:?}
r=$b/root
d=$r/ram
python3 -B -m recovery.builder.build_keys "$b"
mkdir -p "$d/usr/lib/locale"
cp -a "$r/usr/lib/locale/C.utf8" "$d/usr/lib/locale/"
for size in 16 20x10 24x12 32x16; do
    gzip -dc "$r/usr/share/consolefonts/CyrSlav-Terminus$size.psf.gz" >"$d/font-$size.psf"
done
mkdir -p "$d/core/hosts/partitions"
cp core/hosts/clone/remote_clone.py recovery/app/*.py recovery/rootfs/{init,dhcp,live-init} "$d/"
cp core/hosts/partitions/{model,efi,grub}.py "$d/core/hosts/partitions/"
ln -sf /usr/sbin/modprobe "$d/sbin/modprobe"
chmod +x "$d/init" "$d/dhcp"
cp "$r"/usr/lib/x86_64-linux-gnu/lib{ssl.so.3,crypto.so.3,ncursesw.so.6,tinfo.so.6} "$d/usr/lib/x86_64-linux-gnu/"
chroot "$d" /usr/bin/python3 -B -c 'import ssl,curses,remote_clone,menu,live,agent; ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT).load_cert_chain("/agent.pem")'
cd "$r"
printf 'ID=dno-recovery\nNAME="DNO Recovery"\nVERSION_ID=%s\n' "$VERSION" >release
chroot . /bin/bash -eo pipefail -c '
source /config/system.env

cd /ram
# Окно распаковки ограничено 8 МиБ. Высокий уровень сжатия нужен только на стенде.
find . -print0 | LC_ALL=C sort -z | cpio --null -o -H newc | zstd -19 --single-thread --zstd=wlog=23 >/ram.zst
cd /
ukify build --linux=/kernel --initrd=/ram.zst --os-release=@/release --cmdline="quiet loglevel=3" --uname="$KERNEL" --output=/recovery.efi
'
if [[ -n ${DNO_SIGN_CERT:-} ]]; then
    sbsign --key "${DNO_SIGN_KEY:?}" --cert "$DNO_SIGN_CERT" --output signed.efi recovery.efi
    sbverify --cert "$DNO_SIGN_CERT" signed.efi
    mv signed.efi recovery.efi
fi

cd - >/dev/null
bash recovery/builder/usb.sh "$b"
