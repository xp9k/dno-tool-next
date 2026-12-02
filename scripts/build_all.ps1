# Весь дистрибутив: Windows (build_win.ps1, обычный и переносной zip) и Linux, МОС 12 и МОС 13 (build_linux.ps1).
#   .\scripts\build_all.ps1                  # dist\dno-tool-<версия>-windows.zip, -windows-portable.zip и dist\rpm\*.rpm
#   .\scripts\build_all.ps1 -Core nuitka     # то же с ядром Nuitka: dist\nuitka\*.zip и dist\rpm-nuitka\*.rpm
#   .\scripts\build_all.ps1 -SkipLinux       # только Windows
#   .\scripts\build_all.ps1 -SkipWindows -Variant mos13
# Версия одна: __version__ в protocol\__init__.py. Выпуск на GitHub - scripts\release.ps1.
[CmdletBinding()]
param(
    [switch]$SkipWindows,
    [switch]$SkipLinux,
    # Какие пакеты Linux собирать (build_linux.ps1 -Variant).
    [ValidateSet('all', 'mos12', 'mos13')][string]$Variant = 'all',
    # Чем собирать ядро: PyInstaller (packaging\dno-core.spec) или Nuitka (packaging\build_core_nuitka.py).
    [ValidateSet('pyinstaller', 'nuitka')][string]$Core = 'pyinstaller',
    # Ядро Windows папкой, а не одним файлом (build_win.ps1 -CoreOnedir, только PyInstaller).
    [switch]$CoreOnedir,
    # Не запускать собранное ядро (packaging\smoke_core.py).
    [switch]$SkipSmoke
)

$ErrorActionPreference = 'Stop'
if ($SkipWindows -and $SkipLinux) { throw 'Нечего собирать: заданы -SkipWindows и -SkipLinux' }
if ($CoreOnedir -and $Core -ne 'pyinstaller') { throw '-CoreOnedir есть только у ядра PyInstaller' }

function Invoke-Script([string]$name, [hashtable]$arguments) {
    Write-Host "=== $name"
    $global:LASTEXITCODE = 0
    & (Join-Path $PSScriptRoot $name) @arguments
    if (-not $?) { throw "$name завершился с ошибкой" }
    if ($LASTEXITCODE -ne 0) { throw "$name завершился с кодом $LASTEXITCODE" }
}

$timer = [Diagnostics.Stopwatch]::StartNew()
if (-not $SkipWindows) {
    Invoke-Script 'build_win.ps1' @{ Zip = $true; Core = $Core; CoreOnedir = [bool]$CoreOnedir; SkipSmoke = [bool]$SkipSmoke }
}
if (-not $SkipLinux) {
    Invoke-Script 'build_linux.ps1' @{ Variant = $Variant; Core = $Core; SkipSmoke = [bool]$SkipSmoke }
}
Write-Host ('=== Готово за {0:N0} мин' -f $timer.Elapsed.TotalMinutes)
