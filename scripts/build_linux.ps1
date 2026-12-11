<#
.SYNOPSIS
Сборка RPM для МОС 12 и МОС 13 на WSL-стенде (Ubuntu + podman, дистрибутив dno-build).

.DESCRIPTION
Результат - dist\rpm\dno-tool-<версия>-1.mos12.x86_64.rpm и ...mos13..., агент хоста dno-agent-<версия>-1.noarch.rpm
(у ядра Nuitka - dist\rpm-nuitka).

Перед сборкой скрипт проверяет стенд: WSL, дистрибутив, podman и то, что на стенде не идёт другая
сборка. Полный вывод сохраняется в build\logs.

Снимок исходников (с незакоммиченными изменениями, без .git, .venv, тестов и сборок) уходит в Linux-ФС
стенда, образ и кэши лежат в /srv/dno-build/next, назад возвращаются только пакеты. Закрытый мастер-ключ
нод на стенд не передаётся никогда; открытый (master-key.pub) входит в пакет.

Пакеты не содержат Qt: dnf доставляет его из репозитория системы, а клиент собирается с официальной Qt
той же версии (МОС 12 - 6.6.2, МОС 13 - 6.11.1; при обновлении Qt в системе поменяйте версию параметром
и пересоберите пакет). Ядро nuitka - packaging/build_core_nuitka.py (Nuitka ставится в контейнер при каждом запуске,
кэш - /srv/dno-build/next/cache); pyinstaller - packaging/dno-core.spec (тот же состав).
Подробности - docs\BUILD.md.

.PARAMETER Variant
Какие пакеты собрать: all (оба), mos12 или mos13.

.PARAMETER Core
Чем собрать ядро: nuitka (по умолчанию, результат в dist\rpm-nuitka) или pyinstaller (dist\rpm).

.PARAMETER Check
Только проверить стенд и показать план, ничего не собирая.

.PARAMETER RebuildImage
Пересобрать образ сборки (обновить зависимости из PyPI). Без него образ пересобирается сам, когда
меняется рецепт (Containerfile, requirements.txt) или версия Qt.

.PARAMETER SkipSmoke
Не запускать собранное ядро в контейнере (packaging/smoke_core.py).

.PARAMETER SkipRecovery
Использовать существующий комплект dist/recovery или штатный EFI из исходников без пересборки.

.PARAMETER Mos12QtVersion
Версия Qt 6 в МОС 12 (rpm -q lib64Qt6Core).

.PARAMETER Mos13QtVersion
Версия Qt 6 в МОС 13.

.PARAMETER Distribution
Дистрибутив WSL стенда.

.EXAMPLE
.\scripts\build_linux.ps1
Оба пакета.

.EXAMPLE
.\scripts\build_linux.ps1 -Variant mos13 -Core pyinstaller
Только МОС 13, ядро PyInstaller.

.EXAMPLE
.\scripts\build_linux.ps1 -Check
Проверить стенд без сборки.
#>
[CmdletBinding()]
param(
    [ValidateSet('all', 'mos12', 'mos13')][string]$Variant = 'all',
    [ValidateSet('pyinstaller', 'nuitka')][string]$Core = 'nuitka',
    [switch]$Check,
    [switch]$RebuildImage,
    [switch]$SkipSmoke,
    [string]$Mos12QtVersion = '6.6.2',
    [string]$Mos13QtVersion = '6.11.1',
    [switch]$SkipRecovery,
    [string]$Distribution = 'dno-build'
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'build_common.ps1')
$root = $DnoRoot
$version = Get-DnoVersion
$cache = Join-Path $root '.cache\linux-build'
$archive = Join-Path $cache 'source.tar'
$destination = (Get-DnoDistDirs $Core).Rpm

function ConvertTo-WslPath([string]$path) {
    $full = [IO.Path]::GetFullPath($path)
    '/mnt/' + $full.Substring(0, 1).ToLowerInvariant() + $full.Substring(2).Replace('\', '/')
}

Invoke-DnoMain 'build_linux' {
    foreach ($qt in @($Mos12QtVersion, $Mos13QtVersion)) {
        if ($qt -notmatch '^6\.\d+\.\d+$') { throw "Версия Qt должна быть вида 6.x.y: $qt" }
    }
    $all = [ordered]@{ mos12 = $Mos12QtVersion; mos13 = $Mos13QtVersion }
    $targets = @($all.Keys | Where-Object { $Variant -eq 'all' -or $Variant -eq $_ })
    $options = @()
    if ($RebuildImage) { $options += 'образ сборки заново' }
    if ($SkipSmoke) { $options += 'без пробного запуска ядра' }
    # Из build_all план и проверки уже показаны.
    if (-not $script:DnoIsNested) {
        Write-Title "Сборка RPM $version"
        Write-Note ('Пакеты: ' + (($targets | ForEach-Object { '{0} (Qt {1})' -f $_.ToUpper().Replace('MOS', 'МОС '), $all[$_] }) -join ', ') +
                    "; ядро: $Core" + $(if ($options) { ', ' + ($options -join ', ') } else { '' }) +
                    "; результат: $($destination.Replace($root + '\', ''))\")
        Assert-Checks 'стенд Linux' { Get-LinuxBuildChecks $Distribution } -Detailed:$Check
        if (-not $SkipRecovery) { Assert-Checks 'стенд DNO Recovery' { Get-RecoveryBuildChecks $Distribution } -Detailed:$Check }
    } else {
        Write-Title "Сборка RPM $version"
    }
    if ($Check) { return }
    # DNO Recovery - по изменению исходников, до снимка исходников: в пакет идут проверенный EFI и метаданные.
    if (-not $script:DnoIsNested -and -not $SkipRecovery) { Invoke-RecoveryBuild $Distribution }

    New-Item -ItemType Directory -Force $cache, $destination | Out-Null
    if (Test-Path $archive) { Remove-Item $archive }
    # Системный bsdtar: tar из Git Bash принимает "D:" за имя удалённого узла.
    Invoke-Step 'Снимок исходников' {
        & (Join-Path $env:SystemRoot 'System32\tar.exe') -C $root --exclude='./.git' --exclude='./.venv' --exclude='./.cache' --exclude='./dist' `
            --exclude='./build' --exclude='./client/build*' --exclude='./tests' --exclude='./master-key.key' --exclude='recovery-core.key' `
            --exclude='./aqtinstall.log' --exclude='__pycache__' --exclude='*.pyc' -cf $archive .
    }

    if (Test-Path "$root\dist\recovery\manifest.json") {
        Invoke-Step 'Комплект Recovery в снимок RPM' {
            & (Join-Path $env:SystemRoot 'System32\tar.exe') -rf $archive -C $root dist/recovery/manifest.json dist/recovery/recovery.efi
        }
    }

    [Console]::OutputEncoding = $DnoUtf8
    # Скрипт стенда копируется с переводами строк LF: checkout из Windows может дать CRLF, а bash их не читает.
    $runnerCopy = Join-Path $cache 'run-wsl-build.sh'
    [IO.File]::WriteAllText($runnerCopy, ([IO.File]::ReadAllText((Join-Path $root 'packaging\linux\run-wsl-build.sh'))).Replace("`r`n", "`n"), $DnoUtf8)
    $python = Join-Path $root '.venv\Scripts\python.exe'

    $built = @()
    $script:BuiltRpms = @()
    foreach ($target in $targets) {
        $arguments = @($Distribution,
                       (ConvertTo-WslPath $archive), $target, $all[$target], (ConvertTo-WslPath $destination))
        if ($RebuildImage) { $arguments += '--rebuild-image' }
        $arguments += "--$Core"
        if ($SkipSmoke) { $arguments += '--skip-smoke' }
        # Стенд сообщает о готовом пакете строкой "@@RPM@@|<имя>".
        Invoke-Step "Пакет $target (Qt $($all[$target]), ядро $Core)" {
            & $python -X utf8 (Join-Path $root "scripts\build_rpm_wsl.py") @arguments 2>&1 | ForEach-Object {
                $line = "$_".Replace([string][char]0, '')
                if ($line.StartsWith('@@RPM@@|')) { $script:BuiltRpms += $line.Substring(8) } else { $line }
            }
        }
        foreach ($name in $script:BuiltRpms) { if ($built -notcontains (Join-Path $destination $name)) { $built += Join-Path $destination $name } }
        $script:BuiltRpms = @()
    }
    Write-Artifacts 'Собрано:' $built
}
