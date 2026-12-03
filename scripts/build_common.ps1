<#
Общие функции скриптов сборки и выпуска (build_win, build_linux, build_all, build_client, release).
Подключение: . (Join-Path $PSScriptRoot 'build_common.ps1')
#>

$DnoRoot = Split-Path -Parent $PSScriptRoot
$DnoCommonScript = $PSCommandPath
$DnoUtf8 = New-Object Text.UTF8Encoding($false)

# Версия программы: __version__ в protocol\__init__.py (одна на клиент, ядро, zip и RPM).
function Get-DnoVersion {
    $line = Get-Content (Join-Path $DnoRoot 'protocol\__init__.py') -Encoding UTF8 |
        Select-String -Pattern '^__version__\s*=\s*"([^"]+)"' | Select-Object -First 1
    if (-not $line) { throw 'Не найдена __version__ в protocol\__init__.py' }
    $line.Matches[0].Groups[1].Value
}

function Format-Elapsed([TimeSpan]$span) {
    if ($span.TotalHours -ge 1) { return '{0} ч {1} мин' -f [int][math]::Floor($span.TotalHours), $span.Minutes }
    if ($span.TotalMinutes -ge 1) { return '{0} мин {1} с' -f [int][math]::Floor($span.TotalMinutes), $span.Seconds }
    '{0} с' -f [int][math]::Round($span.TotalSeconds)
}

function Format-Size([long]$bytes) {
    if ($bytes -ge 1GB) { return '{0:N1} ГБ' -f ($bytes / 1GB) }
    if ($bytes -ge 1MB) { return '{0:N0} МБ' -f ($bytes / 1MB) }
    '{0:N0} КБ' -f ($bytes / 1KB)
}

# Часы сборки общие на вложенные скрипты: время шагов build_win внутри build_all идёт от начала build_all.
if (-not $global:DnoBuildClock) { $global:DnoBuildClock = [Diagnostics.Stopwatch]::StartNew() }

function Write-Title([string]$text) {
    Write-Host ''
    Write-Host "=== $text" -ForegroundColor Cyan
}

# Шаг сборки: время от начала скрипта в начале строки.
function Write-Step([string]$text) {
    $at = $global:DnoBuildClock.Elapsed
    Write-Host ('[{0:00}:{1:00}] ' -f [int][math]::Floor($at.TotalMinutes), $at.Seconds) -NoNewline -ForegroundColor DarkGray
    Write-Host "==> $text" -ForegroundColor White
}

function Write-Note([string]$text) { Write-Host "    $text" -ForegroundColor DarkGray }
function Write-Warn([string]$text) { Write-Host "Внимание: $text" -ForegroundColor Yellow }
function Write-Done([string]$text) { Write-Host $text -ForegroundColor Green }

# Внешняя программа как шаг сборки. Предупреждения в stderr не прерывают её (в PowerShell 5.1 при "Stop"
# они стали бы ошибкой), итог проверяется по коду возврата. Вывод идёт через Write-Host: так он попадает
# в журнал сборки и не смешивается с возвращаемым значением функций.
function Invoke-Step([string]$what, [scriptblock]$action) {
    Write-Step $what
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $global:LASTEXITCODE = 0
    try {
        & $action 2>&1 | ForEach-Object { Write-Host "$_" }
    } finally {
        $ErrorActionPreference = $previous
    }
    if ($LASTEXITCODE -ne 0) { throw "Шаг «$what» завершился с кодом $LASTEXITCODE" }
    if ($timer.Elapsed.TotalSeconds -ge 10) { Write-Note ('{0}: {1}' -f $what, (Format-Elapsed $timer.Elapsed)) }
}

# Код возврата команды без вывода и без исключений (для проверок окружения).
function Test-Command([scriptblock]$action) {
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $global:LASTEXITCODE = 0
    try { & $action *> $null } catch { $global:LASTEXITCODE = 1 } finally { $ErrorActionPreference = $previous }
    $LASTEXITCODE -eq 0
}

# Проверки окружения: Name - что проверялось, Ok - результат, Fix - что сделать, Warning - не мешает сборке.
function New-Check([string]$name, [bool]$ok, [string]$fix = '', [switch]$Warning) {
    [pscustomobject]@{ Name = $name; Ok = $ok; Fix = $fix; Warning = [bool]$Warning }
}

function Assert-Checks([string]$title, [scriptblock]$collect) {
    Write-Step "Проверка: $title"
    $checks = @(& $collect)
    foreach ($check in $checks) {
        if ($check.Ok) {
            Write-Host "    [ok]  $($check.Name)" -ForegroundColor Green
            continue
        }
        if ($check.Warning) {
            Write-Host "    [!]   $($check.Name)" -ForegroundColor Yellow
        } else {
            Write-Host "    [нет] $($check.Name)" -ForegroundColor Red
        }
        if ($check.Fix) { Write-Host "          $($check.Fix)" -ForegroundColor DarkGray }
    }
    $failed = @($checks | Where-Object { -not $_.Ok -and -not $_.Warning })
    if ($failed) { throw "Не готово ($title): $(($failed | ForEach-Object { $_.Name }) -join '; ')" }
}

# Сборка Windows: компиляторы, Qt, .venv и сборщик ядра.
function Get-WindowsBuildChecks([string]$QtDir, [string]$MinGWDir, [string]$Core) {
    $venv = Join-Path $DnoRoot '.venv\Scripts'
    $python = Join-Path $venv 'python.exe'
    $hasPython = Test-Path $python
    $venvFix = 'py -3.14 -m venv .venv; .venv\Scripts\python -m pip install -r requirements.txt'
    $checks = @(
        (New-Check "Python в .venv ($python)" $hasPython $venvFix),
        (New-Check 'cmake и ninja в .venv' ((Test-Path (Join-Path $venv 'cmake.exe')) -and (Test-Path (Join-Path $venv 'ninja.exe'))) '.venv\Scripts\python -m pip install -r requirements.txt'),
        (New-Check "Qt 6 ($QtDir)" (Test-Path (Join-Path $QtDir 'bin\windeployqt.exe')) 'Укажите каталог Qt: -QtDir <путь>\mingw_64 (там должен быть bin\windeployqt.exe)'),
        (New-Check "MinGW ($MinGWDir)" (Test-Path (Join-Path $MinGWDir 'bin\g++.exe')) 'Укажите каталог MinGW: -MinGWDir <путь> (там должен быть bin\g++.exe)')
    )
    if ($Core -eq 'pyinstaller') {
        $ok = $hasPython -and (Test-Command { & $python -c 'import PyInstaller' })
        $checks += New-Check 'PyInstaller' $ok '.venv\Scripts\python -m pip install -r requirements.txt'
    } else {
        $ok = $hasPython -and (Test-Command { & $python -c 'import nuitka, zstandard' })
        $checks += New-Check 'Nuitka и zstandard' $ok 'Поставятся в .venv сами (packaging\nuitka-requirements.txt)' -Warning
        $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
        $msvc = $false
        if (Test-Path $vswhere) {
            $found = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
            $msvc = [bool]$found
        }
        $checks += New-Check 'Компилятор MSVC для Nuitka' $msvc 'Установите Visual Studio Build Tools (C++): без них Nuitka спросит, скачать ли MinGW или Zig' -Warning
    }
    $checks
}

# Сборка Linux: WSL-стенд, podman в нём и свободная блокировка стенда.
function Get-LinuxBuildChecks([string]$Distribution) {
    $env:WSL_UTF8 = '1'
    $wsl = Get-Command wsl.exe -ErrorAction SilentlyContinue
    $checks = @((New-Check 'WSL (wsl.exe)' ([bool]$wsl) 'Включите WSL: wsl --install'))
    $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
    $checks += New-Check 'Системный tar.exe' (Test-Path $tar) 'Нужна Windows 10 1803 или новее'
    if (-not $wsl) { return $checks }
    $names = @(& wsl.exe -l -q 2>$null | ForEach-Object { "$_".Replace([string][char]0, '').Trim() } | Where-Object { $_ })
    $hasDistribution = $names -contains $Distribution
    $checks += New-Check "Дистрибутив WSL $Distribution" $hasDistribution "Стенд сборки описан в docs\BUILD.md (раздел Linux); другой дистрибутив: -Distribution <имя>"
    if (-not $hasDistribution) { return $checks }
    $podman = Test-Command { & wsl.exe -d $Distribution -u root --exec sh -c 'command -v podman' }
    $checks += New-Check "podman в $Distribution" $podman "wsl -d $Distribution -u root -- apt install -y podman"
    $free = Test-Command { & wsl.exe -d $Distribution -u root --exec sh -c 'mkdir -p /srv/dno-build/next && flock -n /srv/dno-build/next/build.lock true' }
    $checks += New-Check 'Стенд свободен (нет другой сборки)' $free 'Дождитесь конца сборки, которая уже идёт на стенде (блокировка /srv/dno-build/next/build.lock)'
    $checks
}

# Каталоги результатов: у сборок PyInstaller и Nuitka имена файлов одинаковые, каталоги разные.
function Get-DnoDistDirs([string]$Core) {
    if ($Core -eq 'nuitka') {
        return [pscustomobject]@{ Windows = Join-Path $DnoRoot 'dist\nuitka'; Rpm = Join-Path $DnoRoot 'dist\rpm-nuitka' }
    }
    [pscustomobject]@{ Windows = Join-Path $DnoRoot 'dist'; Rpm = Join-Path $DnoRoot 'dist\rpm' }
}

# Файлы выпуска версии: их имена ищет обновление программы (core/services/updater.py).
function Get-DnoReleaseFiles([string]$Core, [string]$Version) {
    $dirs = Get-DnoDistDirs $Core
    [ordered]@{
        windows  = Join-Path $dirs.Windows "dno-tool-$Version-windows.zip"
        portable = Join-Path $dirs.Windows "dno-tool-$Version-windows-portable.zip"
        mos12    = Join-Path $dirs.Rpm "dno-tool-$Version-1.mos12.x86_64.rpm"
        mos13    = Join-Path $dirs.Rpm "dno-tool-$Version-1.mos13.x86_64.rpm"
    }
}

# Итоговая таблица: файлы и папки с размерами.
function Write-Artifacts([string]$title, [string[]]$paths) {
    $items = @($paths | Where-Object { $_ -and (Test-Path -LiteralPath $_) })
    if (-not $items) { return }
    Write-Host ''
    Write-Host $title -ForegroundColor Green
    foreach ($path in $items) {
        $item = Get-Item -LiteralPath $path
        if ($item.PSIsContainer) {
            $size = (Get-ChildItem -LiteralPath $path -Recurse -File | Measure-Object Length -Sum).Sum
            $shown = $item.FullName + '\'
        } else {
            $size = $item.Length
            $shown = $item.FullName
        }
        Write-Host ('  {0,8}  {1}' -f (Format-Size $size), $shown.Replace($DnoRoot + '\', ''))
    }
}

# Подтверждение действия; без консоли (ввод перенаправлен) - только с -Yes.
function Confirm-Step([string]$question, [bool]$yes) {
    if ($yes) { return $true }
    if ([Console]::IsInputRedirected) { throw "Нужно подтверждение ($question): запустите скрипт с -Yes" }
    $answer = Read-Host "$question [y/N]"
    $answer -match '^\s*(y|yes|д|да)\s*$'
}

# Тело скрипта: журнал build\logs\<имя>-<время>.log, понятная ошибка вместо трассировки PowerShell.
# Скрипт, вызванный другим скриптом сборки, журнал не ведёт и ошибку передаёт вызвавшему.
function Invoke-DnoMain([string]$name, [scriptblock]$body) {
    $self = $MyInvocation.PSCommandPath
    $here = Split-Path -Parent $DnoCommonScript
    $nested = @(Get-PSCallStack | ForEach-Object { $_.ScriptName } | Where-Object {
        $_ -and $_ -ne $self -and $_ -ne $DnoCommonScript -and (Split-Path -Parent $_) -eq $here
    }).Count -gt 0
    $log = $null
    if (-not $nested) {
        $global:DnoBuildClock = [Diagnostics.Stopwatch]::StartNew()
        $logs = Join-Path $DnoRoot 'build\logs'
        New-Item -ItemType Directory -Force $logs | Out-Null
        Get-ChildItem $logs -Filter "$name-*.log" | Sort-Object LastWriteTime -Descending | Select-Object -Skip 19 |
            Remove-Item -ErrorAction SilentlyContinue
        $log = Join-Path $logs ('{0}-{1:yyyyMMdd-HHmmss}.log' -f $name, (Get-Date))
        try { Start-Transcript -Path $log -Force | Out-Null } catch { $log = $null }
    }
    $failed = $null
    try {
        & $body
    } catch {
        if ($nested) { throw }
        $failed = $_
    } finally {
        if ($log) { try { Stop-Transcript | Out-Null } catch { } }
    }
    # Код возврата последней внешней программы (например, неудачной проверки) не должен выглядеть сбоем скрипта.
    $global:LASTEXITCODE = 0
    if ($nested) { return }
    Write-Host ''
    if ($failed) {
        Write-Host "Ошибка: $($failed.Exception.Message)" -ForegroundColor Red
        # Место нужно только неожиданной ошибке: у throw "текст" скриптов сборки сообщение уже всё объясняет.
        if ($failed.InvocationInfo -and $failed.InvocationInfo.ScriptName -and $failed.FullyQualifiedErrorId -ne $failed.Exception.Message) {
            Write-Host ('  место: {0}:{1}' -f $failed.InvocationInfo.ScriptName.Replace($DnoRoot + '\', ''), $failed.InvocationInfo.ScriptLineNumber) -ForegroundColor DarkGray
        }
        Write-Host ('Прошло {0}' -f (Format-Elapsed $global:DnoBuildClock.Elapsed)) -ForegroundColor DarkGray
        if ($log) { Write-Host "Журнал: $log" -ForegroundColor DarkGray }
        exit 1
    }
    Write-Done ('Готово за {0}' -f (Format-Elapsed $global:DnoBuildClock.Elapsed))
    if ($log) { Write-Host "Журнал: $log" -ForegroundColor DarkGray }
}
