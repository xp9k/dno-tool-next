#!/bin/bash
# Запуск из корня проекта под блокировкой сборки. В кэше нет ключей или профиля USB.
set -euo pipefail
cache=${1:?}
work=${2:?}
mode=${3:-normal}
fingerprint=$(sha256sum recovery/config/* recovery/builder/{fetch,base,assemble}.sh | sha256sum | cut -d' ' -f1)
base="$cache/$fingerprint"
if [[ $mode == update || ! -f $base/root/packages.lock ]]; then
    echo "Подготовка базовой системы $fingerprint"
    fresh=$work/base
    bash recovery/builder/fetch.sh "$fresh"
    bash recovery/builder/base.sh "$fresh"
    cp "$fresh/packages.lock" "$fresh/root/"
    mkdir -p "$cache"
    if [[ -d $base ]]; then mv "$base" "$work/previous-base"; fi
    mkdir "$base"
    mv "$fresh/root" "$base/"
else
    echo "Базовая система из кэша $fingerprint"
fi
cp -a --reflink=auto "$base/root" "$work/root"
