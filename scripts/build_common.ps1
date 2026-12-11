<#
Общие функции скриптов сборки и выпуска (build_win, build_linux, build_all, build_client, release).
Подключение: . (Join-Path $PSScriptRoot 'build_common.ps1')

Вывод: на экран - план, одна строка на шаг (итог и время), предупреждения и ошибки. Полный вывод
внешних программ - только в журнал build\logs\<скрипт>-<время>.log; при сбое шага на экран выводятся
строки с ошибками и конец его вывода. -Verbose у любого скрипта показывает весь вывод по ходу.
#>

$DnoRoot = Split-Path -Parent $PSScriptRoot
$DnoCommonScript = $PSCommandPath
$DnoUtf8 = New-Object Text.UTF8Encoding($false)
# Каталоги Qt и MinGW по умолчанию (параметры -QtDir и -MinGWDir скриптов их перекрывают).
$DnoQtDir = 'D:\Qt\6.12.0\mingw_64'
$DnoMinGWDir = 'D:\Qt\Tools\mingw1310_64'
# Заголовки Vulkan (KhronosGroup/Vulkan-Headers): Qt Gui ищет их при настройке CMake и без них пишет
# «Could NOT find WrapVulkanHeaders». На сборку не влияют: клиент Vulkan не использует.
$DnoVulkanHeadersDir = 'D:\Qt\Tools\Vulkan-Headers'

# Аргумент CMake с каталогом заголовков Vulkan, если они установлены.
function Get-DnoVulkanArgs {
    $include = Join-Path $DnoVulkanHeadersDir 'include'
    if (Test-Path (Join-Path $include 'vulkan\vulkan.h')) { return @("-DVulkan_INCLUDE_DIR=$($include -replace '\\', '/')") }
    @()
}

# Дистрибутив WSL стенда сборки Linux.
$DnoDistribution = 'dno-build'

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

# Строка в журнал сборки (если он открыт).
function Write-DnoLog([string]$text) {
    if ($global:DnoBuildLog) { $global:DnoBuildLog.WriteLine($text) }
}

# Строка на экран и в журнал.
function Write-Line([string]$text = '', [string]$Color = '', [switch]$NoNewline) {
    if ($Color) { Write-Host $text -ForegroundColor $Color -NoNewline:$NoNewline } else { Write-Host $text -NoNewline:$NoNewline }
    Write-DnoLog $text
}

function Get-StampText {
    $at = $global:DnoBuildClock.Elapsed
    '[{0:00}:{1:00}] ' -f [int][math]::Floor($at.TotalMinutes), $at.Seconds
}

function Write-Title([string]$text) {
    Write-Line ''
    Write-Line "=== $text" Cyan
}

# Шаг без внешней программы: время от начала скрипта в начале строки.
function Write-Step([string]$text) {
    Write-Host (Get-StampText) -NoNewline -ForegroundColor DarkGray
    Write-Line $text White
}

function Write-Note([string]$text) { Write-Line "    $text" DarkGray }
function Write-Warn([string]$text) { Write-Line "Внимание: $text" Yellow }
function Write-Done([string]$text) { Write-Line $text Green }

# Строки вывода, по которым видно причину сбоя.
$DnoErrorPattern = '(?i)(\berror\b|\bfatal\b|\bfailed\b|traceback|exception|ошибка|не удалось|не найден)'

# Внешняя программа как шаг сборки: на экране одна строка "шаг ... ok, время", весь вывод - в журнал.
# Предупреждения в stderr не прерывают шаг (в PowerShell 5.1 при "Stop" они стали бы ошибкой), итог
# проверяется по коду возврата. При сбое на экран выводятся строки с ошибками и конец вывода шага.
function Invoke-Step([string]$what, [scriptblock]$action) {
    $verbose = [bool]$global:DnoBuildVerbose
    Write-Host (Get-StampText) -NoNewline -ForegroundColor DarkGray
    Write-Host "$what " -NoNewline -ForegroundColor White
    if ($verbose) { Write-Host '' }
    Write-DnoLog ''
    Write-DnoLog "==> $what"
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $lines = 0
    $tail = New-Object 'System.Collections.Generic.Queue[string]'
    $errors = New-Object 'System.Collections.Generic.List[object]'
    $shown = 0
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $global:LASTEXITCODE = 0
    $failure = $null
    try {
        & $action 2>&1 | ForEach-Object {
            $line = "$_"
            $lines++
            Write-DnoLog $line
            $tail.Enqueue($line)
            if ($tail.Count -gt 15) { [void]$tail.Dequeue() }
            if ($errors.Count -lt 30 -and $line -match $DnoErrorPattern) { $errors.Add(@($lines, $line)) }
            if ($verbose) {
                Write-Host $line
            } elseif ($timer.ElapsedMilliseconds - $shown -ge 500) {
                # Ход длинного шага - последней строкой вывода в полосе прогресса консоли.
                $shown = $timer.ElapsedMilliseconds
                $status = $line.Trim()
                if ($status.Length -gt 100) { $status = $status.Substring(0, 97) + '...' }
                if ($status) { Write-Progress -Activity $what -Status $status }
            }
        }
    } catch {
        $failure = $_.Exception.Message
    } finally {
        $ErrorActionPreference = $previous
        if (-not $verbose) { Write-Progress -Activity $what -Completed }
    }
    $code = $LASTEXITCODE
    if (-not $failure -and $code -eq 0) {
        $elapsed = if ($timer.Elapsed.TotalSeconds -ge 1) { ', ' + (Format-Elapsed $timer.Elapsed) } else { '' }
        if ($verbose) { Write-Host "    ok$elapsed" -ForegroundColor Green } else { Write-Host "ok$elapsed" -ForegroundColor Green }
        Write-DnoLog "<== ok$elapsed"
        return
    }
    $reason = if ($failure) { $failure } else { "код $code" }
    if (-not $verbose) { Write-Host "ошибка ($reason)" -ForegroundColor Red }
    Write-DnoLog "<== ошибка ($reason)"
    if (-not $verbose) {
        $firstTail = $lines - $tail.Count + 1
        $before = @($errors | Where-Object { $_[0] -lt $firstTail })
        if ($before) {
            Write-Host '    Строки с ошибками:' -ForegroundColor DarkGray
            $before | ForEach-Object { Write-Host "      $($_[1])" -ForegroundColor Red }
        }
        if ($tail.Count) {
            Write-Host '    Конец вывода:' -ForegroundColor DarkGray
            $tail | ForEach-Object {
                if ($_ -match $DnoErrorPattern) { Write-Host "      $_" -ForegroundColor Red } else { Write-Host "      $_" }
            }
        }
    }
    throw "Шаг «$what» завершился с ошибкой ($reason)"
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

# Пройденные проверки сворачиваются в одну строку; подробно - только проблемы (все пункты - с -Detailed).
function Assert-Checks([string]$title, [scriptblock]$collect, [switch]$Detailed) {
    Write-Host (Get-StampText) -NoNewline -ForegroundColor DarkGray
    Write-Host "Проверка: $title " -NoNewline -ForegroundColor White
    $checks = @(& $collect)
    $failed = @($checks | Where-Object { -not $_.Ok -and -not $_.Warning })
    $warned = @($checks | Where-Object { -not $_.Ok -and $_.Warning })
    Write-DnoLog "Проверка: $title"
    if (-not $failed -and -not $warned) {
        Write-Host ('ok ({0})' -f $checks.Count) -ForegroundColor Green
    } elseif ($failed) {
        Write-Host 'не готово' -ForegroundColor Red
    } else {
        Write-Host 'ok, есть предупреждения' -ForegroundColor Yellow
    }
    foreach ($check in $checks) {
        if ($check.Ok) {
            Write-DnoLog "    [ok]  $($check.Name)"
            if ($Detailed) { Write-Host "    [ok]  $($check.Name)" -ForegroundColor Green }
            continue
        }
        if ($check.Warning) { Write-Line "    [!]   $($check.Name)" Yellow } else { Write-Line "    [нет] $($check.Name)" Red }
        if ($check.Fix) { Write-Line "          $($check.Fix)" DarkGray }
    }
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

# Один и тот же сборщик для отдельной команды, Windows и обеих целей RPM.
function Invoke-RecoveryBuild([string]$Distribution = $DnoDistribution, [string]$Mode = 'normal') {
    $env:WSL_UTF8 = '1'
    $python = Join-Path $DnoRoot '.venv\Scripts\python.exe'
    Invoke-Step 'DNO Recovery: проверка комплекта, сборка при изменениях' {
        & $python -X utf8 (Join-Path $DnoRoot 'scripts\build_recovery.py') --distribution $Distribution --mode $Mode
    }
}

# Стенд сборки DNO Recovery: дистрибутив WSL и python3-cryptography в нём (build_keys.py).
function Get-RecoveryBuildChecks([string]$Distribution = $DnoDistribution) {
    $env:WSL_UTF8 = '1'
    $wsl = Get-Command wsl.exe -ErrorAction SilentlyContinue
    $checks = @((New-Check 'WSL для DNO Recovery (wsl.exe)' ([bool]$wsl) 'Включите WSL или соберите без Recovery: -SkipRecovery'))
    if (-not $wsl) { return $checks }
    $names = @(& wsl.exe -l -q 2>$null | ForEach-Object { "$_".Replace([string][char]0, '').Trim() } | Where-Object { $_ })
    $has = $names -contains $Distribution
    $checks += New-Check "Дистрибутив WSL $Distribution (DNO Recovery)" $has 'Стенд описан в docs\BUILD.md; без Recovery: -SkipRecovery'
    if (-not $has) { return $checks }
    $crypto = Test-Command { & wsl.exe -d $Distribution -u root --exec python3 -c 'import cryptography' }
    $checks += New-Check "python3-cryptography в $Distribution" $crypto "wsl -d $Distribution -u root -- apt install -y python3-cryptography"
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
        agent    = Join-Path $dirs.Rpm "dno-agent-$Version-1.noarch.rpm"
    }
}

# Итоговая таблица: файлы и папки с размерами.
function Write-Artifacts([string]$title, [string[]]$paths) {
    $items = @($paths | Where-Object { $_ -and (Test-Path -LiteralPath $_) })
    if (-not $items) { return }
    Write-Line ''
    Write-Line $title Green
    foreach ($path in $items) {
        $item = Get-Item -LiteralPath $path
        if ($item.PSIsContainer) {
            $size = (Get-ChildItem -LiteralPath $path -Recurse -File | Measure-Object Length -Sum).Sum
            $shown = $item.FullName + '\'
        } else {
            $size = $item.Length
            $shown = $item.FullName
        }
        Write-Line ('  {0,8}  {1}' -f (Format-Size $size), $shown.Replace($DnoRoot + '\', ''))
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
# Скрипт, вызванный другим скриптом сборки, пишет в журнал вызвавшего и ошибку передаёт ему;
# $script:DnoIsNested говорит телу, что его вызвал другой скрипт (тот уже проверил окружение).
function Invoke-DnoMain([string]$name, [scriptblock]$body) {
    $self = $MyInvocation.PSCommandPath
    $here = Split-Path -Parent $DnoCommonScript
    $nested = @(Get-PSCallStack | ForEach-Object { $_.ScriptName } | Where-Object {
        $_ -and $_ -ne $self -and $_ -ne $DnoCommonScript -and (Split-Path -Parent $_) -eq $here
    }).Count -gt 0
    $script:DnoIsNested = $nested
    $log = $null
    if (-not $nested) {
        $global:DnoBuildClock = [Diagnostics.Stopwatch]::StartNew()
        # -Verbose: весь вывод на экран; сами командлеты подробностей не пишут.
        $global:DnoBuildVerbose = $VerbosePreference -ne 'SilentlyContinue'
        $VerbosePreference = 'SilentlyContinue'
        $logs = Join-Path $DnoRoot 'build\logs'
        New-Item -ItemType Directory -Force $logs | Out-Null
        Get-ChildItem $logs -Filter "$name-*.log" | Sort-Object LastWriteTime -Descending | Select-Object -Skip 19 |
            Remove-Item -ErrorAction SilentlyContinue
        $log = Join-Path $logs ('{0}-{1:yyyyMMdd-HHmmss}.log' -f $name, (Get-Date))
        try {
            $global:DnoBuildLog = New-Object IO.StreamWriter($log, $false, (New-Object Text.UTF8Encoding($true)))
            $global:DnoBuildLog.AutoFlush = $true
            Write-DnoLog ('{0}, {1:yyyy-MM-dd HH:mm:ss}' -f $name, (Get-Date))
        } catch { $log = $null; $global:DnoBuildLog = $null }
    }
    $failed = $null
    try {
        & $body
    } catch {
        if ($nested) { throw }
        $failed = $_
    } finally {
        if (-not $nested -and $failed) {
            Write-Line ''
            Write-Line "Ошибка: $($failed.Exception.Message)" Red
            # Место нужно только неожиданной ошибке: у throw "текст" скриптов сборки сообщение уже всё объясняет.
            if ($failed.InvocationInfo -and $failed.InvocationInfo.ScriptName -and $failed.FullyQualifiedErrorId -ne $failed.Exception.Message) {
                Write-Line ('  место: {0}:{1}' -f $failed.InvocationInfo.ScriptName.Replace($DnoRoot + '\', ''), $failed.InvocationInfo.ScriptLineNumber) DarkGray
            }
        }
        if (-not $nested) {
            $total = Format-Elapsed $global:DnoBuildClock.Elapsed
            if ($failed) { Write-Line "Прошло $total" DarkGray } else { Write-Line ''; Write-Done "Готово за $total" }
            if ($global:DnoBuildLog) { $global:DnoBuildLog.Dispose(); $global:DnoBuildLog = $null }
            if ($log) { Write-Host "Журнал: $log" -ForegroundColor DarkGray }
        }
    }
    # Код возврата последней внешней программы (например, неудачной проверки) не должен выглядеть сбоем скрипта.
    $global:LASTEXITCODE = 0
    if ($failed) { exit 1 }
}
