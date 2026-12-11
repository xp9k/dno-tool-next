# Сборка и поставка

Три цели: Windows, МОС 12, МОС 13. Версия берётся из `protocol/__init__.py`.

| Что | Скрипт | Результат |
| --- | --- | --- |
| Windows | `.\scripts\build_win.ps1 [-Variant all\|installed\|portable] [-Core pyinstaller\|nuitka] [-Zip] [-CoreOnedir] [-SkipSmoke] [-Check] [-Jobs N]` | `dist\nuitka\dno-tool\` и `dist\nuitka\dno-tool-portable\` (ядро Nuitka, по умолчанию; с `-Core pyinstaller` - в `dist\`; `-CoreOnedir` - только с `-Core pyinstaller`; с `-Zip` ещё `dist\dno-tool-<версия>-windows.zip` и `-windows-portable.zip`). Варианты - условная компиляция: установленный хранит системные данные в `%ProgramData%\dno-tool` (клиент `-DDNO_PORTABLE=OFF`), переносной - в `data\` рядом с программой (клиент `-DDNO_PORTABLE=ON`, ядро с `DNO_PORTABLE=1`: признак `dno-portable` внутри сборки, проверяет `check_core_bundle.py`) |
| МОС 12 и МОС 13 | `.\scripts\build_linux.ps1 [-Variant all\|mos12\|mos13] [-Core pyinstaller\|nuitka] [-SkipSmoke] [-RebuildImage] [-Check] [-Mos12QtVersion X] [-Mos13QtVersion X] [-Distribution имя]` | `dist\rpm-nuitka\dno-tool-<версия>-1.mos12.x86_64.rpm` и `...mos13...` |
| Весь дистрибутив | `.\scripts\build_all.ps1 [-Only windows,installed,portable,linux,mos12,mos13] [-Core pyinstaller\|nuitka] [-CoreOnedir] [-SkipSmoke] [-Check]` | запускает два предыдущих (Windows с `-Zip`); без `-Only` - всё |
| Выпуск на GitHub | `.\scripts\release.ps1 [-Build] [-Core auto\|pyinstaller\|nuitka] [-Auto] [-DryRun] [-Replace] [-Yes] [-NotesFile файл] [-Repo владелец/репозиторий]` | релиз `vX.Y.Z` с двумя zip и двумя RPM (с `-Build` нужен `-Core pyinstaller` или `-Core nuitka`; `auto`, по умолчанию, ищет готовый набор) |
| Клиент для разработки | `.\scripts\build_client.ps1 [-Config Debug\|Release] [-Target цель] [-Test выражение] [-NoTests]` | `client\build\dno-tool.exe`, ctest |

Общее у всех скриптов (`scripts/build_common.ps1`):

- Справка: `Get-Help .\scripts\build_all.ps1 -Detailed` (параметры и примеры), `-Examples` - только примеры.
- Перед сборкой - проверка окружения со списком `[ok]`/`[нет]` и подсказкой, что сделать: Qt, MinGW, `.venv`,
  PyInstaller или Nuitka и MSVC; для Linux - WSL, дистрибутив `dno-build`, podman и то, что на стенде не идёт
  другая сборка. `-Check` (у `build_win`, `build_linux`, `build_all`) - только проверка и план, без сборки.
  `build_all` проверяет обе стороны до начала: занятый стенд Linux обнаружится сразу, а не после сборки Windows.
- Вывод краткий: план, одна строка на шаг с итогом и временем (`[12:34] Сборка клиента (обычная) ok, 1 мин 20 с`),
  предупреждения и ошибки; пройденные проверки - одной строкой (все пункты - с `-Check`). Ход длинного шага -
  последняя строка его вывода в полосе прогресса консоли. В конце - список собранных файлов с размерами и общее время.
- Полный вывод внешних программ (cmake, компилятор, PyInstaller, Nuitka, стенд Linux) - только в журнал
  `build\logs\<скрипт>-<время>.log` (хранятся 20 последних на скрипт). При сбое шага на экран выводятся строки с
  ошибками и конец его вывода, затем причина и путь к журналу. `-Verbose` у любого скрипта показывает весь вывод по
  ходу. Скрипт, вызванный другим (`build_win` из `build_all`), пишет в журнал вызвавшего, а план и проверки не
  повторяет: `build_all` проверяет обе стороны сам.

Сборок два вида, они отличаются только тем, чем собрано ядро (`-Core`, по умолчанию `nuitka`):

| | PyInstaller (`-Core pyinstaller`) | Nuitka (`-Core nuitka`) |
| --- | --- | --- |
| Ядро | `packaging/dno-core.spec` | `packaging/build_core_nuitka.py` (тот же состав, точка входа `packaging/dno_core_nuitka_entry.py`) |
| Проверка состава | `packaging/check_core_bundle.py` по самому файлу | `packaging/check_core_bundle.py --nuitka-report` по `dno-core.dist` и отчёту компиляции |
| Windows | `dist\dno-tool\`, `dist\dno-tool-portable\`, zip в `dist\` | то же в `dist\nuitka\` |
| МОС 12 и МОС 13 | `dist\rpm\*.rpm` | `dist\rpm-nuitka\*.rpm` |
| Что нужно | PyInstaller из `requirements.txt` | Nuitka и zstandard (`packaging/nuitka-requirements.txt`, ставятся сами), в Windows компилятор MSVC (Build Tools) |

Имена файлов у обоих видов одинаковые, поэтому они лежат в разных каталогах. Клиент один и тот же (каталог
сборки клиента общий). Оба вида после сборки запускают ядро на временном каталоге данных и проверяют ответы
API (`packaging/smoke_core.py`, отключается `-SkipSmoke`). На стенде Linux образ один на оба вида.

`release.ps1` публикует релиз `xp9k/dno-tool-next` через `gh`. Порядок: проверки -> сборка (только с `-Build -Core ...`,
через `build_all.ps1`) -> поиск файлов -> сводка -> подтверждение -> публикация. До сборки проверяется всё, что может
помешать: описание, коммит отправлен на GitHub, вход в GitHub (`GITHUB_TOKEN_WRITE` в файле `.env.tokens` в корне,
в git не входит, иначе `gh auth login`), релиза этой версии ещё нет (заменить - `-Replace`). Без `-Build` скрипт сам
находит полный набор из четырёх файлов текущей версии (`dist` или `dist\nuitka` + `dist\rpm-nuitka`, при двух
наборах - более свежий, `-Core` выбирает явно) и предупреждает, если файлы собраны раньше последнего коммита.

Описание релиза - `-NotesFile`, раздел `## [X.Y.Z]` файла `CHANGELOG.md` или `build\release-notes-<версия>.md`. Если
описания нет, скрипт пишет туда черновик из заголовков коммитов после прошлого тега и останавливается; черновик
считается готовым, когда из него удалена первая строка-комментарий. Таблица `### Файлы` (система и имя файла) и
строка установки добавляются сами, если их нет. Итоговое описание - `build\release-notes-<версия>-final.md`.
`-Auto` - выпуск без участия человека: без готового описания (или с черновиком) описанием становятся заголовки коммитов
после прошлого тега, подтверждение не спрашивается; проверки остаются (`.\scripts\release.ps1 -Build -Core nuitka -Auto`).
`-DryRun` показывает сводку и ничего не публикует. Перед публикацией скрипт спрашивает подтверждение; без консоли
(ввод перенаправлен, например из агента) нужен `-Yes`. Имена файлов выбраны под обновление программы
(`core/services/updater.py`): в Windows оно качает `-windows.zip`, на МОС - пакет того выпуска, который стоит на
машине (`ROSA_OS_VERSION` из `/etc/os-release`: `.mos12.` или `.mos13.`); нет пакета этого выпуска - ближайший
старее, затем новее.

Linux собирается из Windows на WSL-стенде (дистрибутив `dno-build`: Ubuntu 24.04 и podman).
Стенд общий с прежним dno-tool, но использует только свой каталог `/srv/dno-build/next`.

## DNO Recovery

Перед упаковкой программы скрипты сверяют `dist\recovery` с исходниками и профилем сборщика. Для сборки изменившейся среды нужен стенд WSL `dno-build`. Отдельная проверка готового комплекта — `.\scripts\build_recovery.ps1 -Verify`, обновление пакетов Ubuntu — `-Update`. Ключ сборщика хранится вне дерева проекта и используется для Windows и обеих версий МОС. Перед переносом стенда прочитайте [о ключах и совместимости](RECOVERY.md#два-ключа-и-совместимость-версий).

## Windows

```
dist\dno-tool\
  dno-tool.exe        загрузчик клиента со значком (600 КБ, без зависимостей)
  dno-core.exe        ядро: один файл со всеми библиотеками внутри (57 МБ)
  qt.conf             Plugins = bin, QmlImports = bin/qml
  assets\             темы, значки, музыка
  assets\setup\       пакеты kmsvnc и dno-agent, образ recovery.efi
  LICENSE, THIRD_PARTY.md  лицензии
  bin\                dno-tool-app.dll (клиент), DLL Qt и рантайм MinGW, плагины Qt, модули QML (bin\qml) для вывода видео камер
```

- Загрузчик нужен потому, что DLL Qt подключены к клиенту неявно, а загрузчик Windows ищет их
  рядом с exe, не в подкаталоге. `client/launcher/launcher.cpp` собран статически, добавляет `bin`
  к поиску DLL (`SetDllDirectoryW`) и вызывает `dnoRunApp` из `bin\dno-tool-app.dll`
  (`client/src/main.cpp`). Процесс остаётся `dno-tool.exe`: имя exe пишется в блокировку
  `QLockFile`, по нему ядро узнаёт клиента, а Qt ищет `qt.conf`, ассеты и `dno-core.exe` рядом
  с ним.
- Раскладка включается опцией CMake `DNO_SPLIT_LAYOUT` (только `build_win.ps1`). Обычная сборка
  для разработки, тестов и снимков остаётся одним `dno-tool.exe`.
- Значок и сведения о версии exe - `client/launcher/dno-tool.rc.in` (значок
  `client/assets/icons/favicon.ico`, 16..256 пикселей); тот же значок у `dno-core.exe` (оба значка после сборки проверяет `packaging/check_exe_icon.py`, затем запускается `dno-core.exe --help`). Значок окна
  клиент ставит сам.
- `windeployqt` запускается на `bin\dno-tool-app.dll`: DLL и плагины ложатся в `bin`.

## Ядро

Ядро - **один файл** `dno-core.exe` / `dno-core` в обоих видах сборки: Nuitka onefile (`packaging/build_core_nuitka.py`, по умолчанию)
или PyInstaller onefile (`packaging/dno-core.spec`, точка входа `packaging/dno_core_entry.py`, один spec для Windows и Linux), лишнее исключено (tkinter, unittest, setuptools, `PIL._avif`, `watchfiles` и др.).
Размер файла 57 МБ на Windows и около 79 МБ на Linux. Основной вес - FFmpeg 9 из PyAV (`av.libs`, 64 МБ),
убрать его без собственной сборки FFmpeg нельзя: он нужен записи камер.

Цена одного файла (измерено на Windows, Python 3.14):

| | один файл (по умолчанию) | папкой (`-CoreOnedir`, `DNO_CORE_ONEDIR=1`, только PyInstaller) |
| --- | --- | --- |
| Размер | 57 МБ | 126 МБ, 237 файлов |
| Запуск ядра | распаковывает ~140 МБ во временный каталог: 2,7-3,5 с на Linux, 1-4 с на Windows | 0,4-0,8 с |
| Временные файлы | `_MEI*` (PyInstaller) или `_MEInuitka_*` (Nuitka) в TEMP или /tmp на время работы, убираются сами | нет |

- **Служба Windows с onefile не проверена.** PyInstaller запускает второй процесс-распаковщик, а
  диспетчер служб ждёт тот процесс, который запустил сам: служба может не стартовать (ошибка 1053 или
  1063). Проверить нужно из окна «Настройки > Ядро», вкладка «Состояние» с правами администратора. Если не запустится,
  для службы остаётся сборка с `-CoreOnedir`.
- **Linux:** systemd запускает `dno-core --service`; загрузчик onefile пробрасывает сигналы дочернему
  процессу. `/tmp` должен допускать запуск (не `noexec`) и вмещать ~140 МБ: на МОС это tmpfs.

## Версия

Одна константа: `__version__` в `protocol/__init__.py`. От неё берутся версия ядра (`/health`), версия
клиента и exe (CMake читает файл при настройке), имя и версия RPM, имя zip. Для нового выпуска
достаточно поменять её и собрать (`build_win.ps1`, `build_linux.ps1`).

## Linux

Из Windows на WSL-стенде: `.\scripts\build_linux.ps1` собирает два пакета, для МОС 12 и для МОС 13
(`-Variant mos12` или `mos13` - один из них). Пакеты **не содержат Qt и другие библиотеки**: Qt 6 есть в
репозиториях обеих систем, поэтому rpm по самому файлу требует `libQt6*.so.6`, а `dnf` доставляет
зависимости. Единственное, что пакет везёт с собой, - ядро одним файлом `dno-core` со своими библиотеками (Python,
FFmpeg 9 из PyAV и др.).

| | МОС 12 | МОС 13 |
| --- | --- | --- |
| Репозитории | ROSA 2021.1 + MOS | ROSA 13 + MOS |
| Qt 6 в системе | 6.6.2 | 6.11.1 |
| glibc / libstdc++ | 2.33 / gcc 11.4 | 2.40 / gcc 14 |
| Образ сборки | Debian 11 (glibc 2.31), gcc 11.4.0 из исходников | Ubuntu 24.04 (glibc 2.39), g++ 14.2 |
| Файл | `dno-tool-<версия>-1.mos12.x86_64.rpm` | `dno-tool-<версия>-1.mos13.x86_64.rpm` |
| Размер RPM / установлено | 79 МБ / 83 МБ | 80 МБ |

Образ сборки (`packaging/linux/Containerfile`) без conda: родной компилятор и библиотеки Debian,
официальный Qt 6 с master.qt.io (`packaging/linux/fetch_qt.py`: SHA1 каждого архива сверяется с
файлом `.sha1`), Python 3.14 - автономная сборка CPython через `uv` (в Debian 3.14 нет), cmake и
ninja из pip. Сборка в образе - `scripts/build_rpm.sh`: клиент (Release) против Qt образа, ядро по
`packaging/build_core_nuitka.py` (или PyInstaller при `DNO_CORE_BUILDER=pyinstaller`), проверка ELF (`packaging/linux/audit_elf.py`), `rpmbuild` по
`packaging/rpm/dno-tool.spec`.

Что учтено:

- **Версия Qt - версия системы.** Клиент использует приватный интерфейс Qt (`QZipReader`/`QZipWriter`
  для архивов значков и ключей, `QtCore/private`). Символ приватного интерфейса называется
  `Qt_6_PRIVATE_API` без минорной версии, поэтому rpm отказывается ставить пакет на Qt **старее**
  сборочной (`Qt_6.6`, `Qt_6.11`), но не на более новую: на новой минорной версии клиент может
  упасть. Версии задаются параметрами `-Mos12QtVersion` и `-Mos13QtVersion` (`rpm -qa | grep Qt6Core`
  на системе). Если в системе обновят Qt, пересоберите пакет.
- **Компилятор - самый новый из тех, чьи требования система выполняет.** Клиент использует libstdc++
  системы, а собранный новым gcc он требует символов вроде `CXXABI_1.3.15`: в МОС 12 (gcc 11.4) их нет, и
  dnf отказывается ставить пакет. Поэтому для МОС 12 образ собирает gcc 11.4.0 из исходников на
  Debian 11 (в нём только gcc 10; сборка один раз, образ кэшируется, архив сверяется с суммами
  sourceware.org), а для МОС 13 берёт g++-14 Ubuntu 24.04 (в системе gcc 14.3). `audit_elf.py` на
  сборке проверяет glibc, `GLIBCXX` и `CXXABI` клиента против пределов системы: у МОС 12 клиент
  получает `GLIBCXX 3.4.29` (предел) и `CXXABI 1.3.9`, у МОС 13 `CXXABI 1.3.15` (предел). Сборка на glibc
  новее системной не годится (Debian 12 давал `GLIBC_2.34`).
- **Клиенту нужна Qt 6.6+.** Код, которому нужна более новая, защищён проверкой `QT_VERSION`
  (смена фильтра прокси-модели - `dno::FilterProxyModel` в `ui/common/filterproxy.h`; остальные различия описаны в `qtcompat.h`; `checkStateChanged` (6.7) заменён на `toggled`).
- Инструменты (`moc`, `rcc`) официального Qt 6.10 и новее требуют glibc 2.34: образ для МОС 13 - Ubuntu
  24.04 (glibc 2.39 не выше 2.40 системы).

### Что проверено

Пакеты не ставились, а проверялись на настоящих машинах (`/tmp`, `dnf install --assumeno`,
`rpm -U --test`, `ldd`, запуск клиента offscreen, `dno-core --help`, затем файлы удалялись):

| Машина | Результат |
| --- | --- |
| МОС 12, 192.168.1.224 (glibc 2.33, Qt 6.6.2) | `dnf` разрешает зависимости, `ldd` чист, клиент на системном Qt и ядро запускаются |
| МОС 13, 172.16.137.39 (glibc 2.40, Qt 6.11.1) | то же, обновление поверх `dno-tool-0.15.17` |

Первая установка пакета включает `dno-core.service` в автозапуск и запускает его (`%post`, только при `$1 -eq 1`);
обновление состояние службы не меняет: отключённая остаётся отключённой, работающая перезапускается.

Не проверено: настоящий графический сеанс (xcb) и службу `dno-core.service` из пакета, просмотр камер
(плагин FFmpeg из пакета Qt Multimedia системы) на Linux.

## Файлы установки на хосты

В Windows и Linux каталог `assets/setup` лежит рядом с `dno-core`. При переносе программы
копируйте его вместе с ядром. Оба сборщика вызывают `packaging/core_assets.py`. Он копирует
RPM kmsvnc из `core/setup/assets` и `recovery.efi` из выбранного комплекта, собирает RPM dno-agent из исходников и
передаёт в ядро контрольную сумму пакета. Для ручной установки та же копия dno-agent
публикуется рядом с RPM программы при сборке МОС.

`packaging/check_core_bundle.py` сверяет SHA-256 всех трёх файлов в готовой поставке
и отклоняет сборку, если внутри ядра есть RPM или EFI. Для Nuitka укажите
`--app-dir <папка программы>`, если программа и отчёт компиляции лежат в разных каталогах.

### kmsvnc

Мастер настройки ставит на хосты VNC-сервер экрана через DRM/KMS из одного RPM для МОС 12 и 13.

- Исходники и рецепт - отдельный проект `..\kmsvnc` рядом с этим (`src/`, `kmsvnc.spec`, `build.sh`, свой git). Путь - параметр `-Source`.
- `.\scripts\build_kmsvnc.ps1 -Update`: сборка в контейнере ROSA 2021.1 (WSL-стенд, образ и пакеты МОС
  скачиваются из сети), затем `scripts/update_kmsvnc_asset.py` кладёт RPM в `core/setup/assets` и
  переписывает имя, SHA-256 и версию в установщике и в настройках. Выпуск пакета (`Release` в spec)
  поднимайте при каждой правке исходников.
- Внутри ядра `packaging/check_core_bundle.py` проверяет модули всех установщиков мастера
  (kmsvnc, x11vnc, KRFB, Veyon, SSH...), скрипты записи GStreamer/FFmpeg и блокировки сеанса, файлы веба.
  x11vnc и GStreamer на хосты ставятся из репозиториев хоста (`dnf`): в программе лежат их установщики
  и скрипты, но не пакеты.
