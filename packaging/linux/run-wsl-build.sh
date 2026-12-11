#!/usr/bin/env bash
# Сборка RPM на WSL-стенде (выполняется внутри WSL от root; запускает scripts/build_linux.ps1):
#   run-wsl-build.sh <архив исходников> <mos12|mos13> <версия Qt> <каталог результатов> [--rebuild-image] [--nuitka|--pyinstaller] [--skip-smoke]
#   --nuitka      ядро Nuitka (по умолчанию; внутри - scripts/build_rpm.sh с DNO_CORE_BUILDER=nuitka)
#   --pyinstaller ядро PyInstaller (образ тот же, DNO_CORE_BUILDER=pyinstaller)
#   --skip-smoke  не запускать собранное ядро в контейнере
# Снимок исходников и образ живут в Linux-ФС стенда (/srv/dno-build/next), на Windows
# возвращаются только готовые пакеты. Контейнеры других проектов стенда не затрагиваются.
set -euo pipefail

ARCHIVE="${1:?Нужен архив исходников}"
VARIANT="${2:?Нужна цель: mos12 или mos13}"
QT_VERSION="${3:?Нужна версия Qt, например 6.12.0}"
DESTINATION="${4:?Нужен каталог результатов}"
shift 4
REBUILD=""
CORE_BUILDER=nuitka
SMOKE=1
BUILDER=""
for option in "$@"; do
    case "${option}" in
        --rebuild-image) REBUILD=--rebuild-image ;;
        --nuitka) CORE_BUILDER=nuitka ;;
        --pyinstaller) CORE_BUILDER=pyinstaller ;;
        --builder=*) BUILDER=${option#*=} ;;
        --skip-smoke) SMOKE=0 ;;
        *) echo "Неизвестный параметр: ${option}" >&2; exit 1 ;;
    esac
done

# До запуска контейнера stdin не должны читать tar или podman build.
input=()
if [[ -n $BUILDER ]]; then
    [[ $BUILDER =~ ^[0-9a-f]{64}$ ]] || exit 2
    exec 3<&0 </dev/null
    input=(-i -e "DNO_RECOVERY_EXPECTED=$BUILDER")
else
    exec 3</dev/null
fi

STATE=/srv/dno-build/next
mkdir -p "${STATE}/cache" "${STATE}/runs"
exec 9>"${STATE}/build.lock"
flock -n 9 || { echo 'На стенде уже идёт сборка dno-tool.' >&2; exit 1; }
command -v podman >/dev/null || { echo 'На стенде нет podman.' >&2; exit 1; }

RUN="${STATE}/runs/$(date +%Y%m%d-%H%M%S)-${VARIANT}-${CORE_BUILDER}"
cleanup() { rm -rf -- "${RUN}"; }
trap cleanup EXIT
mkdir -p "${RUN}"
tar -C "${RUN}" -xf "${ARCHIVE}"
# Снимок из Windows может нести CRLF.
find "${RUN}/scripts" "${RUN}/packaging" -type f \( -name '*.sh' -o -name '*.py' \) -exec sed -i 's/\r$//' {} +

# Образ пересобирается, только если изменился рецепт (Containerfile, requirements.txt) или версия Qt.
HASH="$(cat "${RUN}/packaging/linux/Containerfile" "${RUN}/packaging/linux/fetch_qt.py" "${RUN}/requirements.txt" | sha256sum | cut -c1-12)"
# Образ и компилятор - см. Containerfile (МОС 12: Debian 11 и gcc 11.4 из исходников; МОС 13: Ubuntu 24.04 и g++-14). Инструменты
# новой официальной Qt (moc, rcc) требуют glibc 2.34. Qt - системная версия цели.
case "${VARIANT}" in
    mos12) BASE_IMAGE=debian:11; GXX_PACKAGE=g++; GCC_SOURCE=11.4.0 ;;
    mos13) BASE_IMAGE=ubuntu:24.04; GXX_PACKAGE=g++-14; GCC_SOURCE= ;;
    *) echo "Неизвестная цель: ${VARIANT} (mos12 или mos13)" >&2; exit 1 ;;
esac
IMAGE="localhost/dno-next-build:${VARIANT}-qt${QT_VERSION}-${HASH}"
if [ "${REBUILD}" = --rebuild-image ] || ! podman image exists "${IMAGE}"; then
    echo "== Образ сборки ${IMAGE}"
    podman build --volume "${STATE}/cache:/cache:Z" --build-arg "QT_VERSION=${QT_VERSION}" --build-arg "BASE_IMAGE=${BASE_IMAGE}" --build-arg "GXX_PACKAGE=${GXX_PACKAGE}" --build-arg "GCC_SOURCE=${GCC_SOURCE}" \
        -t "${IMAGE}" -f "${RUN}/packaging/linux/Containerfile" "${RUN}"
fi

echo "== Сборка пакета (${VARIANT}, Qt ${QT_VERSION}, ядро ${CORE_BUILDER})"
# Кэш стенда подключается и к сборке: колёса Nuitka/zstandard и кэш компилятора C между запусками.
podman run --rm "${input[@]}" -v "${RUN}:/work:Z" -v "${STATE}/cache:/cache:Z" -e "DNO_TARGET=${VARIANT}" \
    -e "DNO_CORE_BUILDER=${CORE_BUILDER}" -e "DNO_CORE_SMOKE=${SMOKE}" -e "NUITKA_CACHE_DIR=/cache/nuitka" \
    -w /work "${IMAGE}" bash scripts/build_rpm.sh <&3 3<&-

mkdir -p "${DESTINATION}"
for rpm in "${RUN}/dist/rpm/"*.rpm; do
    cp "${rpm}" "${DESTINATION}/"
    echo "@@RPM@@|$(basename "${rpm}")"
done
