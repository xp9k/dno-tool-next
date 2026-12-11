<#
.SYNOPSIS
Сборка Windows: клиент (C++/Qt) и ядро (PyInstaller или Nuitka), обычная и переносная копия.

.DESCRIPTION
Результат - папки dist\dno-tool и dist\dno-tool-portable (с -Zip ещё архивы
dist\dno-tool-<версия>-windows.zip и -windows-portable.zip); у ядра Nuitka всё то же в dist\nuitka.
Python и Qt на машине пользователя не нужны: клиент находит dno-core.exe рядом с собой.

Перед сборкой скрипт проверяет окружение (Qt, MinGW, .venv, сборщик ядра) и сразу говорит, чего
не хватает и как это исправить. Полный вывод сохраняется в build\logs.

Варианты различаются местом системных данных (условная компиляция, а не файл рядом с exe):
  installed  %ProgramData%\dno-tool (клиент с -DDNO_PORTABLE=OFF, ядро без признака);
  portable   <папка программы>\data (клиент с -DDNO_PORTABLE=ON, ядро с признаком dno-portable
             внутри сборки). Служба, установленная из копии, берёт данные там же.

Раскладка папки:
  dno-tool.exe   загрузчик клиента (значок программы), запускается двойным щелчком
  dno-core.exe   ядро: один файл со всеми библиотеками внутри
  qt.conf        указывает Qt на плагины в bin
  assets\        темы, значки, RPM и образ EFI в setup\
  bin\           клиент (dno-tool-app.dll), DLL и плагины Qt, рантайм MinGW

Ядро nuitka - packaging\build_core_nuitka.py, каталог сборки build\nuitka*, нужен компилятор MSVC (Build Tools),
Nuitka и zstandard ставятся в .venv сами; pyinstaller - packaging\dno-core.spec (тот же состав), каталог
build\pyinstaller*. Клиент от выбора ядра не зависит.

.PARAMETER Variant
Что собрать: all (обе копии), installed (обычная) или portable (переносная).

.PARAMETER Core
Чем собрать ядро: nuitka (по умолчанию, результат в dist\nuitka) или pyinstaller (dist).

.PARAMETER Zip
Упаковать каждую копию в zip (их публикует release.ps1).

.PARAMETER Check
Только проверить окружение и показать план, ничего не собирая.

.PARAMETER CoreOnedir
Ядро PyInstaller папкой dno-core-lib вместо одного файла (только с -Core pyinstaller).

.PARAMETER SkipSmoke
Не запускать собранное ядро (packaging\smoke_core.py).

.PARAMETER SkipRecovery
Использовать существующий комплект dist/recovery или штатный EFI из исходников без пересборки.

.PARAMETER Jobs
Число параллельных компиляций C у Nuitka (по умолчанию - все ядра процессора).

.EXAMPLE
.\scripts\build_win.ps1 -Zip
Обе копии и их архивы.

.EXAMPLE
.\scripts\build_win.ps1 -Variant portable
Только переносная копия.

.EXAMPLE
.\scripts\build_win.ps1 -Core pyinstaller -Zip
Ядро PyInstaller, результат в dist.

.EXAMPLE
.\scripts\build_win.ps1 -Check
Проверить окружение без сборки.
#>
[CmdletBinding()]
param(
    [ValidateSet("all", "installed", "portable")][string]$Variant = "all",
    [ValidateSet("pyinstaller", "nuitka")][string]$Core = "nuitka",
    [switch]$Zip,
    [switch]$Check,
    [switch]$CoreOnedir,
    [switch]$SkipSmoke,
    [switch]$SkipRecovery,
    [int]$Jobs = 0,
    [string]$QtDir = "D:\Qt\6.12.0\mingw_64",
    [string]$MinGWDir = "D:\Qt\Tools\mingw1310_64"
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot 'build_common.ps1')
$root = $DnoRoot
$venv = Join-Path $root ".venv\Scripts"
$python = Join-Path $venv "python.exe"
$nuitka = $Core -eq "nuitka"
$distRoot = (Get-DnoDistDirs $Core).Windows
$version = Get-DnoVersion
$script:Results = @()

# Ядро PyInstaller по packaging\dno-core.spec: один файл dno-core.exe, с -CoreOnedir - файл и каталог
# dno-core-lib. Открытая часть служебного мастер-ключа нод в git не хранится: есть файл - spec кладёт его
# внутрь. DNO_PORTABLE=1 - признак переносной сборки внутри ядра. Возвращает то, что копируется в папку программы.
function Build-CorePyInstaller([bool]$portable, [string]$work, [string]$label) {
    if ($CoreOnedir) { $env:DNO_CORE_ONEDIR = "1" } else { Remove-Item Env:DNO_CORE_ONEDIR -ErrorAction SilentlyContinue }
    if ($portable) { $env:DNO_PORTABLE = "1" } else { Remove-Item Env:DNO_PORTABLE -ErrorAction SilentlyContinue }
    try {
        Invoke-Step "PyInstaller (ядро, $label)" {
            & $python -m PyInstaller --noconfirm --clean --log-level WARN `
                --distpath (Join-Path $work "dist") --workpath (Join-Path $work "work") `
                (Join-Path $root "packaging\dno-core.spec")
        }
    } finally {
        Remove-Item Env:DNO_PORTABLE -ErrorAction SilentlyContinue
    }
    if ($CoreOnedir) { return Join-Path $work "dist\dno-core\dno-core.exe" }
    return Join-Path $work "dist\dno-core.exe"
}

# Ядро Nuitka (packaging\build_core_nuitka.py): один файл dno-core.exe, рядом dno-core.dist и отчёт
# компиляции - по ним проверяется состав (скомпилированные модули файлами не лежат).
function Build-CoreNuitka([bool]$portable, [string]$work, [string]$label) {
    $arguments = @((Join-Path $root "packaging\build_core_nuitka.py"), "--output-dir", $work)
    if ($portable) { $arguments += "--portable" }
    if ($Jobs -gt 0) { $arguments += "--jobs=$Jobs" }
    Invoke-Step "Nuitka (ядро, $label)" { & $python @arguments }
    return Join-Path $work "dno-core.exe"
}

function Build-Variant([bool]$portable) {
    $suffix = if ($portable) { "-portable" } else { "" }
    $label = if ($portable) { "переносная" } else { "обычная" }
    # Свой каталог сборки клиента и ядра на вариант: определение DNO_PORTABLE_BUILD меняет
    # библиотеку клиента, общий каталог пересобирался бы целиком при каждом переключении.
    $build = Join-Path $root "client\build-release$suffix"
    $work = Join-Path $root "build\$Core$suffix"
    $dist = Join-Path $distRoot "dno-tool$suffix"
    $portableFlag = if ($portable) { "ON" } else { "OFF" }
    Write-Title "Windows, $label сборка, ядро $Core"

    # 1. Клиент: Release без пути к .venv разработки (ядро берётся только рядом с exe),
    # раскладка с загрузчиком: dno-tool.exe + dno-tool-app.dll.
    Invoke-Step "Настройка клиента ($label)" {
        cmake -S (Join-Path $root "client") -B $build -G Ninja `
            "-DCMAKE_PREFIX_PATH=$QtDir" "-DCMAKE_BUILD_TYPE=Release" `
            "-DCMAKE_CXX_COMPILER=$MinGWDir\bin\g++.exe" "-DDNO_DEV_CORE=OFF" "-DDNO_DEPLOY_QT=OFF" `
            "-DDNO_SPLIT_LAYOUT=ON" "-DDNO_PORTABLE=$portableFlag" @(Get-DnoVulkanArgs)
    }
    Invoke-Step "Сборка клиента ($label)" { cmake --build $build --target dno-tool dno-tool-app }

    if (Test-Path $dist) {
        # Ядро, оставшееся от прежней проверки этой сборки, держит файлы каталога (журнал, база).
        Get-CimInstance Win32_Process -Filter "Name = 'dno-core.exe' OR Name = 'dno-tool.exe'" |
            Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($dist + "\", [StringComparison]::OrdinalIgnoreCase) } |
            ForEach-Object {
                Write-Note "Останов $($_.Name) (PID $($_.ProcessId)) из $dist"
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
    Invoke-Step "windeployqt ($label)" {
        windeployqt --release --no-translations --no-system-d3d-compiler --no-opengl-sw `
            --include-plugins qoffscreen --qmldir (Join-Path $root "client\src\ui\cameras\qml") --verbose 0 (Join-Path $bin "dno-tool-app.dll")
    }

    # 2. Ядро.
    if ($nuitka) {
        $coreFiles = Build-CoreNuitka $portable $work $label
    } else {
        $coreFiles = Build-CorePyInstaller $portable $work $label
    }
    $coreDir = Split-Path -Parent $coreFiles
    Copy-Item $coreFiles $dist
    if ($CoreOnedir) { Copy-Item -Recurse (Join-Path $coreDir "dno-core-lib") $dist }
    Copy-Item -Recurse (Join-Path $coreDir "assets\setup") (Join-Path $dist "assets")

    # 3. Проверка: оба исполняемых файла на месте, клиент собран с плагинами, ядро отвечает на --help.
    foreach ($file in @("dno-tool.exe", "dno-core.exe", "qt.conf", "bin\dno-tool-app.dll", "bin\Qt6Core.dll",
                        "bin\platforms\qwindows.dll", "assets\themes\manifest.json")) {
        if (-not (Test-Path (Join-Path $dist $file))) { throw "В сборке нет $file" }
    }
    # Состав сборки: внешние RPM и EFI в assets\setup, внутри ядра модули всех установщиков
    # мастера (x11vnc, kmsvnc, KRFB...), скрипты записи GStreamer/FFmpeg, файлы веб-интерфейса (без них
    # страница входа отвечает 404) и вариант сборки (признак dno-portable есть только в переносной).
    $variantArg = if ($portable) { "--portable" } else { "--installed" }
    if ($nuitka) {
        Invoke-Step "Состав ядра ($label)" {
            & $python (Join-Path $root "packaging\check_core_bundle.py") (Join-Path $work "dno-core.dist") `
                --nuitka-report (Join-Path $work "compilation-report.xml") --app-dir $dist $variantArg
        }
    } else {
        $coreTarget = if ($CoreOnedir) { $dist } else { Join-Path $dist "dno-core.exe" }
        Invoke-Step "Состав ядра ($label)" { & $python (Join-Path $root "packaging\check_core_bundle.py") $coreTarget $variantArg }
    }
    # Значок программы вшит в оба exe (иначе проводник покажет обычный значок).
    Invoke-Step "Значок exe" { & $python (Join-Path $root "packaging\check_exe_icon.py") (Join-Path $dist "dno-tool.exe") (Join-Path $dist "dno-core.exe") }
    Invoke-Step "dno-core.exe --help" { & (Join-Path $dist "dno-core.exe") --help | Out-Null }
    # Запуск ядра на временном каталоге данных и ответы API.
    if (-not $SkipSmoke) {
        Invoke-Step "Запуск ядра ($label)" { & $python (Join-Path $root "packaging\smoke_core.py") (Join-Path $dist "dno-core.exe") }
    }

    $script:Results += $dist
    if ($Zip) {
        # Имя архива ищет обновление (core/services/updater.py system_target): -windows и -windows-portable.
        $archive = Join-Path $distRoot "dno-tool-$version-windows$suffix.zip"
        if (Test-Path $archive) { Remove-Item $archive }
        Invoke-Step "Архив ($label)" { Compress-Archive -Path $dist -DestinationPath $archive -ErrorAction Stop }
        $script:Results += $archive
    }
}

Invoke-DnoMain 'build_win' {
    if ($CoreOnedir -and $nuitka) { throw "-CoreOnedir есть только у ядра PyInstaller: добавьте -Core pyinstaller" }
    $variants = @()
    if ($Variant -in @("all", "installed")) { $variants += "обычная" }
    if ($Variant -in @("all", "portable")) { $variants += "переносная" }
    $archives = if ($Zip) { ", с архивами zip" } else { "" }
    $coreNote = $Core
    if ($CoreOnedir) { $coreNote += " (папкой)" }
    if ($SkipSmoke) { $coreNote += ", без пробного запуска" }
    # Из build_all план и проверки уже показаны.
    if (-not $script:DnoIsNested) {
        Write-Title "Сборка Windows $version"
        Write-Note "Копии: $($variants -join ', ')$archives; ядро: $coreNote; результат: $($distRoot.Replace($root + '\', ''))\"
        Assert-Checks 'окружение Windows' { Get-WindowsBuildChecks $QtDir $MinGWDir $Core } -Detailed:$Check
        if (-not $SkipRecovery) { Assert-Checks 'стенд DNO Recovery' { Get-RecoveryBuildChecks } -Detailed:$Check }
    }
    if ($Check) { return }
    # DNO Recovery - по изменению исходников, до сборки ядра (build_all делает это сам один раз).
    if (-not $script:DnoIsNested -and -not $SkipRecovery) { Invoke-RecoveryBuild }

    $env:PATH = "$MinGWDir\bin;$QtDir\bin;$venv;$env:PATH"
    # Nuitka и zstandard ставятся в .venv по требованию: сборке PyInstaller они не нужны.
    if ($nuitka -and -not (Test-Command { & $python -c "import nuitka, zstandard" })) {
        Invoke-Step "Установка Nuitka" { & $python -m pip install -r (Join-Path $root "packaging\nuitka-requirements.txt") }
    }
    if ($Variant -in @("all", "installed")) { Build-Variant $false }
    if ($Variant -in @("all", "portable")) { Build-Variant $true }
    Write-Artifacts 'Собрано:' $script:Results
}
