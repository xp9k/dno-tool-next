#!/usr/bin/env bash
# Сборка RPM dno-tool для МОС (ROSA). Запуск из корня проекта, обычно внутри образа сборки
# (packaging/linux/Containerfile; из Windows - scripts/build_linux.ps1):
#   DNO_TARGET=mos12 bash scripts/build_rpm.sh
# Пакет не содержит Qt: зависимости клиента от Qt 6 выдаёт rpm по самому файлу, dnf доставляет их из
# репозитория системы (в МОС 12 - Qt 6.6.2, в МОС 13 - 6.11.1). Клиент собирается с официальной Qt
# той же версии (docs/BUILD.md).
# Переменные:
#   DNO_TARGET        mos12 или mos13: суффикс выпуска RPM и пределы версий системных библиотек
#   QT_DIR            префикс Qt 6 (в образе - официальная сборка /opt/qt/<версия>/gcc_64)
#   DNO_CORE_BUILDER  nuitka (по умолчанию, packaging/build_core_nuitka.py; Nuitka и zstandard ставятся из
#                     packaging/nuitka-requirements.txt, если их нет в окружении) или pyinstaller
#                     (packaging/dno-core.spec, тот же состав)
#   DNO_CORE_SMOKE    1 (по умолчанию) - запустить собранное ядро и проверить ответы API (packaging/smoke_core.py)
# Нужны: rpmbuild, cmake, ninja, g++, Qt 6 с приватными заголовками, python с requirements.txt и
# pyinstaller, patchelf. Результат - dist/rpm/*.rpm (dno-tool цели и dno-agent noarch, core/agents/rpm.py).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Временный ключ доступен только во время сборки внутри контейнера, вне /work и кэша.
if [[ -n ${DNO_RECOVERY_EXPECTED:-} ]]; then
    DNO_RECOVERY_KEY_FILE=$(mktemp /dev/shm/recovery.XXXXXXXX)
    export DNO_RECOVERY_KEY_FILE
    trap 'rm -f -- "$DNO_RECOVERY_KEY_FILE"' EXIT
    printf 'raw:' > "$DNO_RECOVERY_KEY_FILE"
    head -c 32 | base64 -w0 >> "$DNO_RECOVERY_KEY_FILE"
    [[ $(stat -c %s "$DNO_RECOVERY_KEY_FILE") == 48 ]] || exit 1
fi
QT_DIR="${QT_DIR:?Не задан QT_DIR: префикс Qt 6}"
PYTHON="${PYTHON:-python}"
TARGET="${DNO_TARGET:?Не задана цель: DNO_TARGET=mos12 или mos13}"
CORE_BUILDER="${DNO_CORE_BUILDER:-nuitka}"
case "${CORE_BUILDER}" in
    pyinstaller|nuitka) ;;
    *) echo "DNO_CORE_BUILDER: pyinstaller или nuitka" >&2; exit 1 ;;
esac
# Пределы самой старой целевой системы: glibc, libstdc++ (GLIBCXX и CXXABI) - их определяют версии gcc
# и glibc системы (МОС 12: gcc 11.4, glibc 2.33; МОС 13: gcc 14.3, glibc 2.40).
case "${TARGET}" in
    mos12) GLIBC_MAX=2.33; GLIBCXX_MAX=3.4.29; CXXABI_MAX=1.3.13 ;;
    mos13) GLIBC_MAX=2.40; GLIBCXX_MAX=3.4.33; CXXABI_MAX=1.3.15 ;;
    *) echo "DNO_TARGET: mos12 или mos13" >&2; exit 1 ;;
esac
VERSION="$(sed -n 's/^__version__ = "\(.*\)"/\1/p' "${ROOT}/protocol/__init__.py")"
[ -n "${VERSION}" ] || { echo "Не найдена версия в protocol/__init__.py" >&2; exit 1; }
WORK="${ROOT}/build/linux-${TARGET}-${CORE_BUILDER}"
STAGE="${WORK}/stage/dno-tool-${VERSION}"
APP="${STAGE}/opt/dno-tool"
rm -rf "${WORK}/stage" "${WORK}/core"

mkdir -p "${APP}" "${STAGE}/linux" "${STAGE}/icon"

echo "=== Клиент (Release, Qt ${QT_DIR}, компилятор: $(${CXX:-c++} --version | head -1)) ==="
# Линковка с библиотеками официальной Qt, собранной на более новой glibc: символы glibc в них
# проверит загрузчик системы, а не компоновщик образа.
cmake -S "${ROOT}/client" -B "${WORK}/client" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="${QT_DIR}" \
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,--allow-shlib-undefined -Wl,-rpath-link,${QT_DIR}/lib" \
    -DDNO_DEV_CORE=OFF -DDNO_DEPLOY_QT=OFF -DDNO_BUILD_TESTS=OFF
# -k 0: при ошибке компиляции собрать всё остальное, чтобы увидеть все ошибки сразу.
cmake --build "${WORK}/client" --target dno-tool -- -k 0
install -m755 "${WORK}/client/dno-tool" "${APP}/dno-tool"
# Путь к Qt образа сборки в готовом файле не нужен: библиотеки ищет загрузчик системы.
patchelf --remove-rpath "${APP}/dno-tool"
strip --strip-unneeded "${APP}/dno-tool"
cp -a "${ROOT}/client/assets" "${APP}/assets"
# Условия лицензии требуют передавать её вместе с программой.
cp "${ROOT}/LICENSE" "${ROOT}/THIRD_PARTY.md" "${APP}/"

CORE_START=$(date +%s)
if [ "${CORE_BUILDER}" = nuitka ]; then
    echo "=== Ядро (Nuitka) ==="
    if ! "${PYTHON}" -c "import nuitka, zstandard" 2>/dev/null; then
        if [ -x /opt/uv-venv/bin/uv ]; then
            /opt/uv-venv/bin/uv pip install --python "$(command -v "${PYTHON}")" --only-binary=zstandard \
                -r "${ROOT}/packaging/nuitka-requirements.txt"
        else
            "${PYTHON}" -m pip install -r "${ROOT}/packaging/nuitka-requirements.txt"
        fi
    fi
    "${PYTHON}" -m nuitka --version | head -1
    # Тот же состав, что у packaging/dno-core.spec; рядом dno-core.dist и отчёт для проверки состава.
    "${PYTHON}" "${ROOT}/packaging/build_core_nuitka.py" --output-dir "${WORK}/core"
else
    echo "=== Ядро (PyInstaller) ==="
    "${PYTHON}" -m PyInstaller --noconfirm --clean --log-level WARN \
        --distpath "${WORK}/core" --workpath "${WORK}/core-work" "${ROOT}/packaging/dno-core.spec"
fi
echo "Ядро собрано за $(( ($(date +%s) - CORE_START) / 60 )) мин"
# Ядро - один файл dno-core со всеми библиотеками внутри.
install -m755 "${WORK}/core/dno-core" "${APP}/dno-core"
cp -a "${WORK}/core/assets/setup" "${APP}/assets/"
[ -f "${ROOT}/master-key.pub" ] && cp "${ROOT}/master-key.pub" "${APP}/" || true

"${APP}/dno-core" --help >/dev/null || { echo "dno-core --help завершился с ошибкой" >&2; exit 1; }
# Состав сборки: внешние RPM и EFI, модули установщиков (x11vnc, kmsvnc, KRFB...), скрипты записи GStreamer/FFmpeg,
# файлы веб-интерфейса. У PyInstaller - по самому файлу, у Nuitka - по dno-core.dist и отчёту компиляции
# (скомпилированные модули файлами не лежат).
if [ "${CORE_BUILDER}" = nuitka ]; then
    "${PYTHON}" "${ROOT}/packaging/check_core_bundle.py" "${WORK}/core/dno-core.dist" \
        --nuitka-report "${WORK}/core/compilation-report.xml" --app-dir "${APP}"
else
    "${PYTHON}" "${ROOT}/packaging/check_core_bundle.py" "${APP}/dno-core"
fi
if [ "${DNO_CORE_SMOKE:-1}" = 1 ]; then
    echo "=== Запуск ядра ==="
    "${PYTHON}" "${ROOT}/packaging/smoke_core.py" "${APP}/dno-core"
fi

echo "=== Проверка ELF ==="
"${PYTHON}" "${ROOT}/packaging/linux/audit_elf.py" "${APP}" --glibc "${GLIBC_MAX}" \
    --client dno-tool --glibcxx "${GLIBCXX_MAX}" --cxxabi "${CXXABI_MAX}"

echo "=== Пакет ==="
cp "${ROOT}/packaging/linux/"{dno-core.service,dno-tool-admin,com.dno-tool.policy,com.dno-tool.desktop,com.dno-tool-admin.desktop} "${STAGE}/linux/"
cp "${ROOT}/client/assets/icons/icon.png" "${STAGE}/icon/dno-tool.png"
cp "${ROOT}/client/assets/icons/icon.svg" "${STAGE}/icon/dno-tool.svg"
TOP="${WORK}/rpmbuild"
rm -rf "${TOP}"
mkdir -p "${TOP}/"{SOURCES,SPECS,BUILD,RPMS,SRPMS}
tar -C "${WORK}/stage" -czf "${TOP}/SOURCES/dno-tool-${VERSION}.tar.gz" "dno-tool-${VERSION}"
cp "${ROOT}/packaging/rpm/dno-tool.spec" "${TOP}/SPECS/"
rpmbuild --define "_topdir ${TOP}" --define "dno_version ${VERSION}" --define "dno_dist ${TARGET}" -bb "${TOP}/SPECS/dno-tool.spec"
mkdir -p "${ROOT}/dist/rpm"
# Тот же пакет агента для ручной установки отдельно от программы.
cp "${APP}/assets/setup/"dno-agent-*.noarch.rpm "${ROOT}/dist/rpm/"
find "${TOP}/RPMS" -name '*.rpm' -exec cp {} "${ROOT}/dist/rpm/" \;
ls -l "${ROOT}/dist/rpm"
