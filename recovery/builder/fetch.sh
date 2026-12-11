#!/bin/bash
# Ubuntu 24.04
set -euo pipefail
export LC_ALL=C
source recovery/config/system.env
mapfile -t packages < recovery/config/packages.txt
work=${1:?}
mkdir -p "$work"/{deb/partial,lists/partial}
cd "$work"
printf 'deb https://archive.ubuntu.com/ubuntu %s main universe\n' "$SUITE" "$SUITE-updates" > sources.list
opts=(-o Dir::Etc::sourcelist="$PWD/sources.list" -o Dir::Etc::sourceparts=- -o Dir::State::lists="$PWD/lists" -o Dir::Cache::archives="$PWD/deb" -o Acquire::Languages=none -o Dir::State::status=/dev/null -o Dir::Cache::pkgcache="" -o Dir::Cache::srcpkgcache="")
apt-get "${opts[@]}" update
apt-get "${opts[@]}" --download-only --no-install-recommends -y install "linux-image-$KERNEL" "linux-modules-extra-$KERNEL" "${packages[@]}"
sha256sum deb/*.deb > packages.lock
