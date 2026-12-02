# Выпуск на GitHub: сборка (build_all.ps1) и публикация релиза vX.Y.Z с файлами
# dno-tool-<версия>-windows.zip, dno-tool-<версия>-windows-portable.zip и dno-tool-<версия>-1.mos12|mos13.x86_64.rpm.
#   .\scripts\release.ps1                      # собрать всё и опубликовать
#   .\scripts\release.ps1 -SkipBuild           # опубликовать уже собранное в dist
#   .\scripts\release.ps1 -SkipBuild -DryRun   # только проверить файлы и описание
#   .\scripts\release.ps1 -Core nuitka         # собрать и опубликовать сборку с ядром Nuitka (dist\nuitka, dist\rpm-nuitka)
# Нужны: gh CLI и файл .env.tokens в корне с GITHUB_TOKEN_WRITE=... (в git не входит).
# Описание релиза - раздел "## [X.Y.Z]" файла CHANGELOG.md или файл из -NotesFile. Без описания
# релиз не публикуется. Уже существующий релиз этой версии заменяется только с -Replace.
# Обновление программы (core/services/updater.py) ищет именно эти имена файлов.
[CmdletBinding()]
param(
    [switch]$SkipBuild,
    [switch]$DryRun,
    [switch]$Replace,
    [string]$NotesFile = '',
    # Какую сборку публиковать: с ядром PyInstaller (dist) или Nuitka (dist\nuitka, dist\rpm-nuitka).
    [ValidateSet('pyinstaller', 'nuitka')][string]$Core = 'pyinstaller',
    [string]$Repo = 'xp9k/dno-tool-next'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

$init = Get-Content (Join-Path $root 'protocol\__init__.py') -Encoding UTF8 |
    Select-String -Pattern '^__version__\s*=\s*"([^"]+)"' | Select-Object -First 1
if (-not $init) { throw 'Не найдена __version__ в protocol\__init__.py' }
$version = $init.Matches[0].Groups[1].Value
$tag = "v$version"
Write-Host "=== Релиз $tag ($Repo)" -ForegroundColor Cyan

# Описание релиза.
$notes = ''
if ($NotesFile) {
    if (-not (Test-Path -LiteralPath $NotesFile -PathType Leaf)) { throw "Нет файла описания: $NotesFile" }
    $notes = (Get-Content -LiteralPath $NotesFile -Encoding UTF8 -Raw).Trim()
} elseif (Test-Path 'CHANGELOG.md') {
    $lines = @(); $inside = $false
    foreach ($line in Get-Content 'CHANGELOG.md' -Encoding UTF8) {
        if ($line.StartsWith("## [$version]")) { $inside = $true; continue }
        if ($inside -and $line.StartsWith('## [')) { break }
        if ($inside) { $lines += $line }
    }
    $notes = ($lines -join [Environment]::NewLine).Trim()
}
if (-not $notes) { throw "Нет описания релиза: добавьте раздел '## [$version]' в CHANGELOG.md или укажите -NotesFile" }

if (-not $DryRun) {
    if (-not (Get-Command gh -ErrorAction SilentlyContinue)) { throw 'Не найден gh CLI: https://cli.github.com/' }
    $tokens = Join-Path $root '.env.tokens'
    if (-not (Test-Path $tokens)) { throw 'Нет файла .env.tokens с GITHUB_TOKEN_WRITE=...' }
    $token = Get-Content $tokens | ForEach-Object { if ($_ -match '^GITHUB_TOKEN_WRITE=(.+)$') { $Matches[1] } } | Select-Object -First 1
    if (-not $token) { throw 'В .env.tokens нет GITHUB_TOKEN_WRITE' }
    $env:GH_TOKEN = $token
}

if (-not $SkipBuild) {
    & (Join-Path $PSScriptRoot 'build_all.ps1') -Core $Core
    if (-not $?) { throw 'Сборка завершилась с ошибкой' }
}

# Файлы релиза: все обязательны, иначе какая-то система осталась бы без обновления.
$zipDir = if ($Core -eq 'nuitka') { Join-Path $root 'dist\nuitka' } else { Join-Path $root 'dist' }
$rpmDir = if ($Core -eq 'nuitka') { Join-Path $root 'dist\rpm-nuitka' } else { Join-Path $root 'dist\rpm' }
$assets = @(
    (Join-Path $zipDir "dno-tool-$version-windows.zip"),
    (Join-Path $zipDir "dno-tool-$version-windows-portable.zip"),
    (Join-Path $rpmDir "dno-tool-$version-1.mos12.x86_64.rpm"),
    (Join-Path $rpmDir "dno-tool-$version-1.mos13.x86_64.rpm")
)
$missing = @($assets | Where-Object { -not (Test-Path -LiteralPath $_ -PathType Leaf) })
if ($missing) { throw ("Нет файлов версии $($version):" + [Environment]::NewLine + ($missing -join [Environment]::NewLine) + [Environment]::NewLine + "Соберите: .\scripts\build_all.ps1 -Core $Core") }
foreach ($asset in $assets) { Write-Host ('  {0} ({1:N1} МБ)' -f (Split-Path $asset -Leaf), ((Get-Item $asset).Length / 1MB)) }
Write-Host ('Описание: {0} строк' -f @($notes -split "\r?\n").Count)
if ($DryRun) { Write-Host 'DryRun: релиз не публикуется'; return }

$notesPath = Join-Path ([IO.Path]::GetTempPath()) "dno-tool-release-notes-$version.md"
[IO.File]::WriteAllText($notesPath, $notes + [Environment]::NewLine, (New-Object Text.UTF8Encoding($false)))
try {
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    & gh release view $tag --repo $Repo *> $null
    $exists = ($LASTEXITCODE -eq 0)
    $ErrorActionPreference = $previous
    if ($exists) {
        if (-not $Replace) { throw "Релиз $tag уже есть на GitHub: для замены добавьте -Replace" }
        Write-Host "Удаление прежнего релиза $tag"
        & gh release delete $tag --repo $Repo --yes --cleanup-tag
        if ($LASTEXITCODE -ne 0) { throw "Не удалось удалить релиз $tag" }
    }
    & gh release create $tag --repo $Repo --title $tag --notes-file $notesPath --latest @assets
    if ($LASTEXITCODE -ne 0) { throw "Не удалось создать релиз $tag" }
} finally {
    Remove-Item -LiteralPath $notesPath -ErrorAction SilentlyContinue
}
Write-Host "=== Релиз $tag опубликован" -ForegroundColor Green
