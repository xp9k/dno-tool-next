#!/bin/bash
# Запуск в отдельном корне из extract.sh.
set -eu
export PATH=/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C
source /config/system.env
k=$KERNEL
mapfile -t modules < /config/modules.txt
d=/ram
mkdir -p $d/{etc,proc,sys,dev,run,tmp,root,var,usr/bin,usr/sbin,usr/lib,lib,bin,sbin}
ln -sf /usr/bin/bash /bin/bash
ln -sf bash /usr/bin/sh
ln -sf gawk /usr/bin/awk
ln -sf /usr/bin/sh /bin/sh
depmod "$k"
di=/usr/lib/dracut/dracut-install
$di -D $d -al bash sh awk grep sed find sort head tail cat sleep sync chmod mkdir readlink cp mv rm ls uname date \
  busybox python3 /usr/lib/python$PYTHON/lib-dynload/*.so \
  /usr/lib/systemd/systemd-udevd /usr/lib/udev/{scsi_id,ata_id} udevadm modprobe ip ping \
  lsblk dmesg fdisk sfdisk blkid blockdev wipefs partx parted partprobe sgdisk mount umount findmnt losetup \
  mkfs.ext4 mkfs.ext3 mkfs.ext2 e2fsck resize2fs tune2fs dumpe2fs e2label \
  mkfs.fat mkfs.vfat fsck.fat fatlabel mkfs.exfat fsck.exfat exfatlabel mkfs.ntfs ntfsresize ntfsfix ntfslabel \
  mkswap swaplabel swapon swapoff mkfs.xfs xfs_admin xfs_growfs xfs_repair mkfs.btrfs btrfs \
  tar gzip zstd efibootmgr smartctl nvme kexec setfont setsid
cp -a /usr/lib/python$PYTHON $d/usr/lib/
pil=/usr/lib/python3/dist-packages/PIL
extensions=("$pil"/_imaging.*.so "$pil"/_imagingft.*.so)
# Расширения Python в deb без бита исполнения, dracut-install пропускает их зависимости.
ldd "${extensions[@]}" | awk '$2=="=>" && $3 ~ /^\// {print $3}' | sort -u > /pil-libs
mapfile -t libs < /pil-libs
mkdir -p "$d$pil" "$d/usr/lib/x86_64-linux-gnu"
cp "${extensions[@]}" "$d$pil/"
cp -L "${libs[@]}" "$d/usr/lib/x86_64-linux-gnu/"
cp "$pil"/*.py "$d$pil/"
mkdir -p "$d/usr/share/fonts" "$d/usr/share/doc/fonts-dejavu-core"
cp /usr/share/fonts/truetype/dejavu/DejaVuSans{,Mono,-Bold}.ttf "$d/usr/share/fonts/"
cp /usr/share/doc/fonts-dejavu-core/copyright "$d/usr/share/doc/fonts-dejavu-core/"
chroot "$d" /usr/bin/python3 -B -c 'from PIL import Image, ImageDraw, ImageFont; ImageFont.truetype("/usr/share/fonts/DejaVuSans.ttf", 20)'
cp -a /usr/lib/udev/rules.d $d/usr/lib/udev/
mkdir -p $d/usr/share
cp -a /usr/share/terminfo $d/usr/share/
mkdir -p $d/lib/modules/$k
cp /lib/modules/$k/modules.{builtin,builtin.modinfo,order} $d/lib/modules/$k/
$di -D $d --kerneldir /lib/modules/$k -m "${modules[@]}"
depmod -b $d "$k"
echo 'root:x:0:0:root:/root:/bin/sh' >$d/etc/passwd
echo 'root:x:0:' >$d/etc/group
ln -sf /proc/self/mounts $d/etc/mtab
for x in reboot poweroff udhcpc clear hostname; do ln -sf /usr/bin/busybox $d/bin/$x; done
cp /boot/vmlinuz-$k /kernel
