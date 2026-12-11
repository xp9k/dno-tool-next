#!/bin/bash
# DNO Recovery на стенде WSL (от root): одноразовая рабочая копия, кэш базовой системы
# Ubuntu, initramfs, UKI и образ USB. Ключ среды (recovery-agent.key) хранится на стенде между сборками:
# новый ключ отнял бы доверие ядра у всех установленных образов.
#   build-recovery.sh <архив исходников> <normal|update|test> <каталог результата>
set -euo pipefail
umask 077
source_tar=${1:?}
mode=${2:?}
out=${3:?}
keys=/srv/dno-build/next/recovery-keys
lock=/srv/dno-build/next/recovery.lock
mkdir -p /srv/dno-build/next
exec 9>"$lock"
flock -n 9 || { echo "Сборка DNO Recovery уже идёт на стенде ($lock)" >&2; exit 1; }
python3 -c 'import cryptography' || { echo "Нужен python3-cryptography: apt install -y python3-cryptography" >&2; exit 1; }
work=$(mktemp -d /var/tmp/dno-recovery.XXXXXXXX)
cleanup() { rm -rf --one-file-system "$work"; }
trap cleanup EXIT
mkdir "$work/src"
tar -xf "$source_tar" -C "$work/src"
# Checkout из Windows может дать CRLF: bash и /init их не читают.
find "$work/src/recovery" -type f ! -name '*.py' ! -name '*.pyc' -exec sed -i 's/\r$//' {} +
install -d -m 700 "$keys" "$work/keys"
if [[ -f $keys/recovery-agent.key ]]; then
    install -m 600 "$keys/recovery-agent.key" "$work/keys/"
fi

cp "$work/src/recovery.conf" "$work/recovery.conf"
cd "$work/src"
umask 022
bash recovery/builder/cache.sh /srv/dno-build/next/recovery-base "$work" "$mode"
export DNO_RECOVERY_CONF="$work/recovery.conf"
bash recovery/builder/build.sh "$work"
test ! -e "$work/root/ram/vm_check.py"
bash recovery/checks/check.sh "$work"
bash recovery/checks/smoke.sh "$work"
if [[ ! -f $keys/recovery-agent.key ]]; then
    install -m 600 "$work/keys/recovery-agent.key" "$keys/"
    echo "Создан ключ среды Recovery: $keys/recovery-agent.key"
fi
mkdir -p "$out"
cp "$work"/root/{recovery.efi,recovery.img,recovery.pub,packages.lock,SHA256SUMS} "$out/"
echo "DNO Recovery собран: $out"
