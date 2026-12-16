# Сборка RPM kmsvnc на WSL-стенде dno-build (контейнер ROSA 2021.1 = база МОС 12; пакет для МОС 12 и 13).
#   .\scripts\build_kmsvnc.ps1            # собрать dist\kmsvnc\kmsvnc-*.rpm
#   .\scripts\build_kmsvnc.ps1 -Update    # и включить пакет в программу (scripts\update_kmsvnc_asset.py)
# Исходники и рецепт - отдельный проект ..\kmsvnc рядом с этим (src\, kmsvnc.spec, build.sh; -Source меняет путь). Пакет
# при сборке копируется из core\setup\assets в assets\setup рядом с ядром, мастер
# настройки ставит его на хосты. После -Update проверьте: pytest (tests\test_setup_install.py) и сборку.
[CmdletBinding()]
param(
    [string]$Distribution = 'dno-build',
    # Проект kmsvnc (по умолчанию соседний каталог).
    [string]$Source = '',
    [switch]$Update
)

$ErrorActionPreference = 'Stop'
$ProjectRoot = Split-Path $PSScriptRoot -Parent
$Out = Join-Path $ProjectRoot 'dist/kmsvnc'
New-Item -ItemType Directory -Force $Out | Out-Null
Get-ChildItem $Out -Filter 'kmsvnc-*.rpm' | Remove-Item -Force
if (-not $Source) { $Source = Join-Path (Split-Path $ProjectRoot -Parent) 'kmsvnc' }
if (-not (Test-Path (Join-Path $Source 'build.sh'))) { throw "Нет проекта kmsvnc: $Source (ожидается build.sh, kmsvnc.spec и src)" }
$Source = (Resolve-Path $Source).Path
$Packaging = (& wsl.exe -d $Distribution -- wslpath -a -u ($Source.Replace('\', '/'))).Trim()
$LinuxOut = (& wsl.exe -d $Distribution -- wslpath -a -u ($Out.Replace('\', '/'))).Trim()
# Скрипт читается через tr: в Windows-checkout возможны CRLF.
# Podman пишет обычный ход сборки в stderr; Windows PowerShell не должен
# прерывать native-процесс на таком сообщении. Ошибку определяет код выхода.
$PreviousErrorAction = $ErrorActionPreference
try {
    $ErrorActionPreference = 'Continue'
    & wsl.exe -d $Distribution -u root -- bash -c "KMSVNC_PACKAGING='$Packaging' bash <(tr -d '\r' < '$Packaging/build.sh') '$LinuxOut'"
    $BuildExitCode = $LASTEXITCODE
} finally {
    $ErrorActionPreference = $PreviousErrorAction
}
if ($BuildExitCode -ne 0) { throw "Сборка kmsvnc завершилась с кодом $BuildExitCode" }
# Пакеты debuginfo и debugsource rpmbuild кладёт рядом: в программу идёт только сам kmsvnc.
$Rpm = Get-ChildItem $Out -Filter 'kmsvnc-*.x86_64.rpm' | Where-Object { $_.Name -notmatch '^kmsvnc-debug(info|source)-' } | Select-Object -First 1
if (-not $Rpm) { throw "В $Out нет собранного kmsvnc-*.x86_64.rpm" }
'{0}  {1}' -f (Get-FileHash $Rpm.FullName -Algorithm SHA256).Hash.ToLower(), $Rpm.Name
if ($Update) {
    $Python = Join-Path $ProjectRoot '.venv\Scripts\python.exe'
    & $Python (Join-Path $PSScriptRoot 'update_kmsvnc_asset.py') $Rpm.FullName
    if ($LASTEXITCODE -ne 0) { throw "update_kmsvnc_asset.py завершился с кодом $LASTEXITCODE" }
}
