<#
.SYNOPSIS
Весь дистрибутив: Windows (обычная и переносная копия в zip) и RPM для МОС 12 и МОС 13.

.DESCRIPTION
Запускает build_win.ps1 -Zip и build_linux.ps1. Перед сборкой проверяет окружение обеих сторон сразу:
недостающий стенд Linux обнаружится до долгой сборки Windows, а не после неё. Полный вывод - build\logs.
Версия одна: __version__ в protocol\__init__.py. Выпуск на GitHub - release.ps1.

.PARAMETER Only
Собрать только часть: windows (обе копии Windows), installed, portable, linux (оба RPM), mos12, mos13.
Можно несколько через запятую. Без параметра собирается всё.

.PARAMETER Core
Чем собрать ядро: nuitka (по умолчанию, результат в dist\nuitka\ и dist\rpm-nuitka) или pyinstaller
(dist\ и dist\rpm).

.PARAMETER Check
Только проверить окружение и показать план, ничего не собирая.

.PARAMETER CoreOnedir
Ядро Windows папкой, а не одним файлом (только с -Core pyinstaller).

.PARAMETER SkipRecovery
Использовать существующий комплект dist/recovery или штатный EFI из исходников без пересборки.

.PARAMETER SkipSmoke
Не запускать собранное ядро (packaging\smoke_core.py).

.EXAMPLE
.\scripts\build_all.ps1
Всё: два zip и два RPM.

.EXAMPLE
.\scripts\build_all.ps1 -Core pyinstaller
То же с ядром PyInstaller.

.EXAMPLE
.\scripts\build_all.ps1 -Only windows
Только Windows.

.EXAMPLE
.\scripts\build_all.ps1 -Only portable,mos13
Переносная копия Windows и пакет МОС 13.

.EXAMPLE
.\scripts\build_all.ps1 -Check
Проверить окружение обеих сторон без сборки.
#>
[CmdletBinding()]
param(
    [ValidateSet('windows', 'installed', 'portable', 'linux', 'mos12', 'mos13')][string[]]$Only = @(),
    [ValidateSet('pyinstaller', 'nuitka')][string]$Core = 'nuitka',
    [switch]$Check,
    [switch]$CoreOnedir,
    [switch]$SkipSmoke,
    [switch]$SkipRecovery
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'build_common.ps1')

# Части сборки -> варианты build_win.ps1 и build_linux.ps1 (all, один или ничего).
function Get-Variant([string[]]$parts, [string]$group, [string]$first, [string]$second) {
    if (-not $Only) { return 'all' }
    $wantFirst = ($Only -contains $group) -or ($Only -contains $first)
    $wantSecond = ($Only -contains $group) -or ($Only -contains $second)
    if ($wantFirst -and $wantSecond) { return 'all' }
    if ($wantFirst) { return $first }
    if ($wantSecond) { return $second }
    ''
}

function Invoke-Script([string]$name, [hashtable]$arguments) {
    $global:LASTEXITCODE = 0
    & (Join-Path $PSScriptRoot $name) @arguments
    if ($LASTEXITCODE -ne 0) { throw "$name завершился с кодом $LASTEXITCODE" }
}

Invoke-DnoMain 'build_all' {
    if ($CoreOnedir -and $Core -ne 'pyinstaller') { throw '-CoreOnedir есть только у ядра PyInstaller: добавьте -Core pyinstaller' }
    $windows = Get-Variant $Only 'windows' 'installed' 'portable'
    $linux = Get-Variant $Only 'linux' 'mos12' 'mos13'
    $version = Get-DnoVersion
    $winArgs = @{ Variant = $windows; Core = $Core; Zip = $true; CoreOnedir = [bool]$CoreOnedir; SkipSmoke = [bool]$SkipSmoke }
    $linuxArgs = @{ Variant = $linux; Core = $Core; SkipSmoke = [bool]$SkipSmoke }

    Write-Title "Сборка дистрибутива $version, ядро $Core"
    $names = @{ all = 'обе'; installed = 'обычная'; portable = 'переносная'; mos12 = 'МОС 12'; mos13 = 'МОС 13' }
    $winText = if ($windows) { "$($names[$windows]) (zip)" } else { 'нет' }
    $linuxText = if ($linux -eq 'all') { 'МОС 12 и МОС 13' } elseif ($linux) { $names[$linux] } else { 'нет' }
    Write-Note "Windows: $winText; Linux: $linuxText"

    # Сначала проверки обеих сторон, затем сборка (вложенные скрипты их не повторяют).
    if ($windows) { Assert-Checks 'окружение Windows' { Get-WindowsBuildChecks $DnoQtDir $DnoMinGWDir $Core } -Detailed:$Check }
    if ($linux) { Assert-Checks 'стенд Linux' { Get-LinuxBuildChecks $DnoDistribution } -Detailed:$Check }
    if (-not $SkipRecovery) { Assert-Checks 'стенд DNO Recovery' { Get-RecoveryBuildChecks } -Detailed:$Check }
    if ($Check) { return }

    # DNO Recovery - один раз на весь дистрибутив, до Windows и Linux (вложенные скрипты его не повторяют).
    if (-not $SkipRecovery) { Invoke-RecoveryBuild }

    if ($windows) { Invoke-Script 'build_win.ps1' $winArgs }
    if ($linux) { Invoke-Script 'build_linux.ps1' $linuxArgs }

    $files = Get-DnoReleaseFiles $Core $version
    $wanted = @()
    if ($windows -in @('all', 'installed')) { $wanted += $files.windows }
    if ($windows -in @('all', 'portable')) { $wanted += $files.portable }
    if ($linux -in @('all', 'mos12')) { $wanted += $files.mos12 }
    if ($linux -in @('all', 'mos13')) { $wanted += $files.mos13 }
    Write-Artifacts "Файлы выпуска ${version}:" $wanted
    if ($wanted.Count -eq 4) {
        $publish = '.\scripts\release.ps1'
        if ($Core -eq 'pyinstaller') { $publish += ' -Core pyinstaller' }
        Write-Note "Опубликовать: $publish"
    }
}
