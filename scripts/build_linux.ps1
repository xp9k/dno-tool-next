# Сборка RPM на WSL-стенде (Ubuntu + podman, дистрибутив dno-build) -> dist\rpm\*.rpm
#   .\scripts\build_linux.ps1                     # оба пакета: для МОС 12 и для МОС 13
#   .\scripts\build_linux.ps1 -Variant mos13      # только один (mos12, mos13)
#   .\scripts\build_linux.ps1 -Core nuitka        # ядро Nuitka вместо PyInstaller -> dist\rpm-nuitka\*.rpm
#   -RebuildImage  пересобрать образ сборки (обновить зависимости из PyPI)
#   -SkipSmoke     не запускать собранное ядро в контейнере (packaging/smoke_core.py)
#
# Ядро: pyinstaller - packaging/dno-core.spec, результат dist\rpm; nuitka - packaging/build_core_nuitka.py
# (тот же состав), результат dist\rpm-nuitka (имена пакетов те же). Образ сборки у обоих один; Nuitka и
# zstandard (packaging/nuitka-requirements.txt) ставятся в контейнер при каждом запуске, кэш pip/uv и
# компилятора C - в /srv/dno-build/next/cache.
#
# Пакеты mos12 и mos13 не содержат Qt: dnf доставляет его из репозитория системы, а клиент
# собирается с официальной Qt той же версии (в МОС 12 - 6.6.2, в МОС 13 - 6.11.1; при обновлении
# Qt в системе поменяйте версию ниже и пересоберите пакет).
# Снимок исходников (с незакоммиченными изменениями, без .git, .venv и сборок) уходит в Linux-ФС
# стенда, образ и кэши лежат в /srv/dno-build/next, назад возвращаются только пакеты.
# Подробности и ограничения - docs/BUILD.md.
param(
    [ValidateSet('all', 'mos12', 'mos13')][string]$Variant = 'all',
    # Версия Qt 6 в целевых системах (rpm -q lib64Qt6Core).
    [string]$Mos12QtVersion = '6.6.2',
    [string]$Mos13QtVersion = '6.11.1',
    [string]$Distribution = 'dno-build',
    [ValidateSet('pyinstaller', 'nuitka')][string]$Core = 'pyinstaller',
    [switch]$RebuildImage,
    [switch]$SkipSmoke
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$cache = Join-Path $root '.cache\linux-build'
$archive = Join-Path $cache 'source.tar'
$destination = if ($Core -eq 'nuitka') { Join-Path $root 'dist\rpm-nuitka' } else { Join-Path $root 'dist\rpm' }
$utf8 = New-Object Text.UTF8Encoding($false)

foreach ($version in @($Mos12QtVersion, $Mos13QtVersion)) {
    if ($version -notmatch '^6\.\d+\.\d+$') { throw "Версия Qt должна быть вида 6.x.y: $version" }
}

function ConvertTo-WslPath([string]$path) {
    $full = [IO.Path]::GetFullPath($path)
    '/mnt/' + $full.Substring(0, 1).ToLowerInvariant() + $full.Substring(2).Replace('\', '/')
}

New-Item -ItemType Directory -Force $cache, $destination | Out-Null
# Закрытый мастер-ключ нод на стенд не передаётся никогда; открытый (master-key.pub) входит в пакет.
if (Test-Path $archive) { Remove-Item $archive }
# Системный bsdtar: tar из Git Bash принимает "D:" за имя удалённого узла.
& (Join-Path $env:SystemRoot 'System32\tar.exe') -C $root --exclude='./.git' --exclude='./.venv' --exclude='./.cache' --exclude='./dist' `
    --exclude='./build' --exclude='./client/build*' --exclude='./tests' --exclude='./master-key.key' `
    --exclude='./aqtinstall.log' --exclude='__pycache__' --exclude='*.pyc' -cf $archive .
if ($LASTEXITCODE -ne 0) { throw "tar завершился с кодом $LASTEXITCODE" }

[Console]::OutputEncoding = $utf8
# Скрипт стенда копируется с переводами строк LF: checkout из Windows может дать CRLF, а bash их не читает.
$runnerCopy = Join-Path $cache 'run-wsl-build.sh'
[IO.File]::WriteAllText($runnerCopy, ([IO.File]::ReadAllText((Join-Path $root 'packaging\linux\run-wsl-build.sh'))).Replace("`r`n", "`n"), $utf8)
$runner = ConvertTo-WslPath $runnerCopy

$all = [ordered]@{ mos12 = $Mos12QtVersion; mos13 = $Mos13QtVersion }
$targets = @()
foreach ($name in $all.Keys) {
    if ($Variant -eq 'all' -or $Variant -eq $name) { $targets += ,@($name, $all[$name]) }
}
foreach ($target in $targets) {
    Write-Host "== Вариант $($target[0]), Qt $($target[1]), ядро $Core"
    $arguments = @('-d', $Distribution, '-u', 'root', '--exec', 'bash', $runner,
                   (ConvertTo-WslPath $archive), $target[0], $target[1], (ConvertTo-WslPath $destination))
    if ($RebuildImage) { $arguments += '--rebuild-image' }
    if ($Core -eq 'nuitka') { $arguments += '--nuitka' }
    if ($SkipSmoke) { $arguments += '--skip-smoke' }
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & wsl.exe @arguments 2>&1 | ForEach-Object { "$_".Replace([string][char]0, '') }
    } finally {
        $ErrorActionPreference = $previous
    }
    if ($LASTEXITCODE -ne 0) { throw "Сборка варианта $($target[0]) завершилась с кодом $LASTEXITCODE" }
}
Write-Host "Готово: $destination"
Get-ChildItem $destination -Filter *.rpm | ForEach-Object { '{0}  {1:N0} МБ' -f $_.Name, ($_.Length / 1MB) }
