# Общая сборка Windows: клиент (C++/Qt) + ядро (PyInstaller или Nuitka), два варианта.
#   .\scripts\build_win.ps1                       # обе папки: dist\dno-tool и dist\dno-tool-portable
#   .\scripts\build_win.ps1 -Zip                  # и архивы dist\dno-tool-<версия>-windows.zip и -windows-portable.zip
#   .\scripts\build_win.ps1 -Variant portable     # только один вариант (installed | portable | all)
#   .\scripts\build_win.ps1 -CoreOnedir           # ядро PyInstaller папкой dno-core-lib вместо одного файла
#   .\scripts\build_win.ps1 -Core nuitka -Zip     # ядро Nuitka: всё то же в dist\nuitka\
#   -SkipSmoke   не запускать собранное ядро (packaging\smoke_core.py)
#   -Jobs N      число параллельных компиляций C у Nuitka (по умолчанию - все ядра процессора)
#
# Ядро:
#   pyinstaller  packaging\dno-core.spec, каталог сборки build\pyinstaller*, результат dist\;
#   nuitka       packaging\build_core_nuitka.py (тот же состав, что у spec), каталог сборки build\nuitka*,
#                результат dist\nuitka\ (имена папок и архивов те же). Нужен компилятор C - MSVC (Build Tools;
#                без него Nuitka предложит скачать MinGW или Zig); Nuitka и zstandard ставятся в .venv сами
#                (packaging\nuitka-requirements.txt).
# Клиент от выбора ядра не зависит: каталог сборки клиента у обоих общий.
#
# Варианты различаются местом системных данных (условная компиляция, а не файл рядом с exe):
#   installed  %ProgramData%\dno-tool (клиент с -DDNO_PORTABLE=OFF, ядро без признака);
#   portable   <папка программы>\data (клиент с -DDNO_PORTABLE=ON, ядро с признаком dno-portable
#              внутри сборки). Служба, установленная из копии, берёт данные там же.
#
# Раскладка папки:
#   dno-tool.exe        загрузчик клиента (значок программы), запускается двойным щелчком
#   dno-core.exe        ядро: один файл со всеми библиотеками внутри
#   qt.conf             указывает Qt на плагины в bin
#   assets\             темы и значки
#   bin\                клиент (dno-tool-app.dll), DLL и плагины Qt, рантайм MinGW
# Python и Qt на машине не нужны: клиент находит dno-core.exe рядом с собой и запускает его сам.
param(
    [string]$QtDir = "D:\Qt\6.12.0\mingw_64",
    [string]$MinGWDir = "D:\Qt\Tools\mingw1310_64",
    [ValidateSet("pyinstaller", "nuitka")][string]$Core = "pyinstaller",
    [switch]$Zip,
    [switch]$CoreOnedir,
    [ValidateSet("all", "installed", "portable")][string]$Variant = "all",
    [switch]$SkipSmoke,
    [int]$Jobs = 0
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$venv = Join-Path $root ".venv\Scripts"
$python = Join-Path $venv "python.exe"
$nuitka = $Core -eq "nuitka"
$distRoot = if ($nuitka) { Join-Path $root "dist\nuitka" } else { Join-Path $root "dist" }
if ($CoreOnedir -and $nuitka) { throw "-CoreOnedir есть только у ядра PyInstaller" }

foreach ($path in @($QtDir, $MinGWDir, $python)) {
    if (-not (Test-Path $path)) { throw "Не найдено: $path" }
}
$env:PATH = "$MinGWDir\bin;$QtDir\bin;$venv;$env:PATH"

function Invoke-Checked([string]$what, [scriptblock]$action) {
    Write-Host "== $what"
    # Внешние программы пишут предупреждения в stderr: в PowerShell 5.1 при "Stop"
    # это прерывало бы сборку. Итог проверяется только по коду возврата.
    $previous = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        # Write-Host, а не вывод в конвейер: иначе строки сборки попали бы в результат функций сборки ядра.
        & $action 2>&1 | ForEach-Object { Write-Host "$_" }
    } finally {
        $ErrorActionPreference = $previous
    }
    if ($LASTEXITCODE -ne 0) { throw "$what завершилось с кодом $LASTEXITCODE" }
}

# Ядро PyInstaller по packaging\dno-core.spec: один файл dno-core.exe, с -CoreOnedir - файл и каталог
# dno-core-lib. Открытая часть служебного мастер-ключа нод в git не хранится: есть файл - spec кладёт его
# внутрь. DNO_PORTABLE=1 - признак переносной сборки внутри ядра. Возвращает то, что копируется в папку программы.
function Build-CorePyInstaller([bool]$portable, [string]$work, [string]$label) {
    if ($CoreOnedir) { $env:DNO_CORE_ONEDIR = "1" } else { Remove-Item Env:DNO_CORE_ONEDIR -ErrorAction SilentlyContinue }
    if ($portable) { $env:DNO_PORTABLE = "1" } else { Remove-Item Env:DNO_PORTABLE -ErrorAction SilentlyContinue }
    try {
        Invoke-Checked "PyInstaller (ядро, $label)" {
            & $python -m PyInstaller --noconfirm --clean --log-level WARN `
                --distpath (Join-Path $work "dist") --workpath (Join-Path $work "work") `
                (Join-Path $root "packaging\dno-core.spec")
        }
    } finally {
        Remove-Item Env:DNO_PORTABLE -ErrorAction SilentlyContinue
    }
    if ($CoreOnedir) { return Join-Path $work "dist\dno-core\*" }
    return Join-Path $work "dist\dno-core.exe"
}

# Ядро Nuitka (packaging\build_core_nuitka.py): один файл dno-core.exe, рядом dno-core.dist и отчёт
# компиляции - по ним проверяется состав (скомпилированные модули файлами не лежат).
function Build-CoreNuitka([bool]$portable, [string]$work, [string]$label) {
    $arguments = @((Join-Path $root "packaging\build_core_nuitka.py"), "--output-dir", $work)
    if ($portable) { $arguments += "--portable" }
    if ($Jobs -gt 0) { $arguments += "--jobs=$Jobs" }
    $timer = [Diagnostics.Stopwatch]::StartNew()
    Invoke-Checked "Nuitka (ядро, $label)" { & $python @arguments }
    Write-Host ("Ядро собрано за {0:N1} мин" -f $timer.Elapsed.TotalMinutes)
    return Join-Path $work "dno-core.exe"
}

function Build-Variant([bool]$portable) {
    $suffix = if ($portable) { "-portable" } else { "" }
    $label = if ($portable) { "переносная" } else { "установленная" }
    # Свой каталог сборки клиента и ядра на вариант: определение DNO_PORTABLE_BUILD меняет
    # библиотеку клиента, общий каталог пересобирался бы целиком при каждом переключении.
    $build = Join-Path $root "client\build-release$suffix"
    $work = Join-Path $root "build\$Core$suffix"
    $dist = Join-Path $distRoot "dno-tool$suffix"
    $portableFlag = if ($portable) { "ON" } else { "OFF" }
    Write-Host "=== Вариант: $label, ядро $Core ($dist)"

    # 1. Клиент: Release без пути к .venv разработки (ядро берётся только рядом с exe),
    # раскладка с загрузчиком: dno-tool.exe + dno-tool-app.dll.
    Invoke-Checked "Настройка клиента ($label)" {
        cmake -S (Join-Path $root "client") -B $build -G Ninja `
            "-DCMAKE_PREFIX_PATH=$QtDir" "-DCMAKE_BUILD_TYPE=Release" `
            "-DCMAKE_CXX_COMPILER=$MinGWDir\bin\g++.exe" "-DDNO_DEV_CORE=OFF" "-DDNO_DEPLOY_QT=OFF" `
            "-DDNO_SPLIT_LAYOUT=ON" "-DDNO_PORTABLE=$portableFlag"
    }
    Invoke-Checked "Сборка клиента ($label)" { cmake --build $build --target dno-tool dno-tool-app }

    if (Test-Path $dist) {
        # Ядро, оставшееся от прежней проверки этой сборки, держит файлы каталога (журнал, база).
        Get-CimInstance Win32_Process -Filter "Name = 'dno-core.exe' OR Name = 'dno-tool.exe'" |
            Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($dist + "\", [StringComparison]::OrdinalIgnoreCase) } |
            ForEach-Object {
                Write-Host "Останов $($_.Name) (PID $($_.ProcessId)) из $dist"
                Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue
            }
        Start-Sleep -Milliseconds 500
        # Пустой каталог может держать проводник или терминал, открытый в нём: тогда каталог
        # остаётся, очищается только содержимое.
        Get-ChildItem -LiteralPath $dist -Force | Remove-Item -Recurse -Force
        Remove-Item -LiteralPath $dist -Force -ErrorAction SilentlyContinue
    }
    $bin = Join-Path $dist "bin"
    New-Item -ItemType Directory -Force $bin | Out-Null
    Copy-Item (Join-Path $build "dno-tool.exe") $dist
    Copy-Item (Join-Path $build "bin\dno-tool-app.dll") $bin
    # Ассеты (темы, иконки) в корне: клиент ищет их в assets\ рядом с dno-tool.exe.
    Copy-Item -Recurse (Join-Path $root "client\assets") (Join-Path $dist "assets")
    # Условия лицензии требуют передавать её вместе с программой.
    Copy-Item (Join-Path $root "LICENSE"), (Join-Path $root "THIRD_PARTY.md") $dist
    # Qt ищет плагины относительно папки программы (там, где dno-tool.exe).
    [IO.File]::WriteAllText((Join-Path $dist "qt.conf"), "[Paths]`r`nPlugins = bin`r`nQmlImports = bin/qml`r`n", (New-Object Text.UTF8Encoding($false)))
    # windeployqt кладёт DLL Qt, рантайм MinGW и плагины рядом с библиотекой клиента, в bin.
    Invoke-Checked "windeployqt ($label)" {
        windeployqt --release --no-translations --no-system-d3d-compiler --no-opengl-sw `
            --include-plugins qoffscreen --qmldir (Join-Path $root "client\src\ui\cameras\qml") --verbose 0 (Join-Path $bin "dno-tool-app.dll")
    }

    # 2. Ядро.
    if ($nuitka) {
        $coreFiles = Build-CoreNuitka $portable $work $label
    } else {
        $coreFiles = Build-CorePyInstaller $portable $work $label
    }
    Copy-Item -Recurse -Force $coreFiles $dist

    # 3. Проверка: оба исполняемых файла на месте, клиент собран с плагинами, ядро отвечает на --help.
    foreach ($file in @("dno-tool.exe", "dno-core.exe", "qt.conf", "bin\dno-tool-app.dll", "bin\Qt6Core.dll",
                        "bin\platforms\qwindows.dll", "assets\themes\manifest.json")) {
        if (-not (Test-Path (Join-Path $dist $file))) { throw "В сборке нет $file" }
    }
    # Состав ядра по самой сборке: RPM kmsvnc (имя и SHA-256 как в установщике), модули всех установщиков
    # мастера (x11vnc, kmsvnc, KRFB...), скрипты записи GStreamer/FFmpeg, файлы веб-интерфейса (без них
    # страница входа отвечает 404) и вариант сборки (признак dno-portable есть только в переносной).
    $variantArg = if ($portable) { "--portable" } else { "--installed" }
    if ($nuitka) {
        Invoke-Checked "Состав ядра ($label)" {
            & $python (Join-Path $root "packaging\check_core_bundle.py") (Join-Path $work "dno-core.dist") `
                --nuitka-report (Join-Path $work "compilation-report.xml") $variantArg
        }
    } else {
        $coreTarget = if ($CoreOnedir) { $dist } else { Join-Path $dist "dno-core.exe" }
        Invoke-Checked "Состав ядра ($label)" { & $python (Join-Path $root "packaging\check_core_bundle.py") $coreTarget $variantArg }
    }
    # Значок программы вшит в оба exe (иначе проводник покажет обычный значок).
    Invoke-Checked "Значок exe" { & $python (Join-Path $root "packaging\check_exe_icon.py") (Join-Path $dist "dno-tool.exe") (Join-Path $dist "dno-core.exe") }
    & (Join-Path $dist "dno-core.exe") --help | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "dno-core.exe --help завершилось с кодом $LASTEXITCODE" }
    # Запуск ядра на временном каталоге данных и ответы API.
    if (-not $SkipSmoke) {
        Invoke-Checked "Запуск ядра ($label)" { & $python (Join-Path $root "packaging\smoke_core.py") (Join-Path $dist "dno-core.exe") }
    }

    $size = [math]::Round(((Get-ChildItem -Recurse $dist | Measure-Object Length -Sum).Sum) / 1MB)
    $coreSize = [math]::Round((Get-Item (Join-Path $dist "dno-core.exe")).Length / 1MB)
    Write-Host "Готово: $dist ($size МБ, ядро $coreSize МБ)"

    if ($Zip) {
        $version = (& $python -c "import sys; sys.path.insert(0, r'$root'); import protocol; print(protocol.__version__)").Trim()
        # Имя архива ищет обновление (core/services/updater.py system_target): -windows и -windows-portable.
        $archive = Join-Path $distRoot "dno-tool-$version-windows$suffix.zip"
        if (Test-Path $archive) { Remove-Item $archive }
        Compress-Archive -Path $dist -DestinationPath $archive
        Write-Host "Архив: $archive"
    }
}

# Nuitka и zstandard ставятся в .venv по требованию: сборке PyInstaller они не нужны.
if ($nuitka) {
    $ErrorActionPreference = "Continue"
    & $python -c "import nuitka, zstandard" 2>&1 | Out-Null
    $ErrorActionPreference = "Stop"
    if ($LASTEXITCODE -ne 0) {
        Invoke-Checked "Установка Nuitka" { & $python -m pip install -r (Join-Path $root "packaging\nuitka-requirements.txt") }
    }
}

$total = [Diagnostics.Stopwatch]::StartNew()
if ($Variant -in @("all", "installed")) { Build-Variant $false }
if ($Variant -in @("all", "portable")) { Build-Variant $true }
Write-Host ("=== Готово за {0:N0} мин" -f $total.Elapsed.TotalMinutes)
