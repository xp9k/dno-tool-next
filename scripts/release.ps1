# Выпуск на GitHub уже собранного дистрибутива: релиз vX.Y.Z с файлами
# dno-tool-<версия>-windows.zip, dno-tool-<версия>-windows-portable.zip и dno-tool-<версия>-1.mos12|mos13.x86_64.rpm.
#   .\scripts\release.ps1                     # найти собранное (PyInstaller или Nuitka) и опубликовать
#   .\scripts\release.ps1 -DryRun             # только показать, что будет опубликовано
#   .\scripts\release.ps1 -Core nuitka        # явно выбрать сборку: dist (pyinstaller) или dist\nuitka, dist\rpm-nuitka (nuitka)
#   .\scripts\release.ps1 -Build -Core nuitka # сначала собрать всё (build_all.ps1), затем опубликовать
#   .\scripts\release.ps1 -Replace            # заменить уже опубликованный релиз этой версии
# Какая сборка есть, скрипт определяет сам: полный набор из четырёх файлов текущей версии в dist (PyInstaller)
# или в dist\nuitka и dist\rpm-nuitka (Nuitka). Если полных наборов два, берётся более свежий.
# Описание релиза - раздел "## [X.Y.Z]" файла CHANGELOG.md или файл из -NotesFile. Без описания релиз не публикуется.
# Вход в GitHub: GITHUB_TOKEN_WRITE из файла .env.tokens в корне (в git не входит), иначе вход gh CLI (gh auth login).
# Обновление программы (core/services/updater.py) ищет именно эти имена файлов.
[CmdletBinding()]
param(
    [switch]$Build,
    [switch]$DryRun,
    [switch]$Replace,
    [string]$NotesFile = '',
    [ValidateSet('auto', 'pyinstaller', 'nuitka')][string]$Core = 'auto',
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

if ($Build) {
    if ($Core -eq 'auto') { throw 'Для -Build укажите -Core pyinstaller или -Core nuitka' }
    & (Join-Path $PSScriptRoot 'build_all.ps1') -Core $Core
    if (-not $?) { throw 'Сборка завершилась с ошибкой' }
}

# Набор файлов сборки: все четыре обязательны, иначе какая-то система осталась бы без обновления.
function Get-Assets([string]$kind) {
    $zipDir = if ($kind -eq 'nuitka') { Join-Path $root 'dist\nuitka' } else { Join-Path $root 'dist' }
    $rpmDir = if ($kind -eq 'nuitka') { Join-Path $root 'dist\rpm-nuitka' } else { Join-Path $root 'dist\rpm' }
    $files = @(
        (Join-Path $zipDir "dno-tool-$version-windows.zip"),
        (Join-Path $zipDir "dno-tool-$version-windows-portable.zip"),
        (Join-Path $rpmDir "dno-tool-$version-1.mos12.x86_64.rpm"),
        (Join-Path $rpmDir "dno-tool-$version-1.mos13.x86_64.rpm")
    )
    $missing = @($files | Where-Object { -not (Test-Path -LiteralPath $_ -PathType Leaf) })
    $newest = $null
    if (-not $missing) { $newest = ($files | ForEach-Object { (Get-Item -LiteralPath $_).LastWriteTime } | Measure-Object -Maximum).Maximum }
    [pscustomobject]@{ Kind = $kind; Files = $files; Missing = $missing; Newest = $newest }
}

$candidates = if ($Core -eq 'auto') { @('pyinstaller', 'nuitka') } else { @($Core) }
$sets = @($candidates | ForEach-Object { Get-Assets $_ })
$complete = @($sets | Where-Object { -not $_.Missing } | Sort-Object Newest -Descending)
if (-not $complete) {
    $report = ($sets | ForEach-Object { "$($_.Kind): нет" + [Environment]::NewLine + (($_.Missing | ForEach-Object { "  $_" }) -join [Environment]::NewLine) }) -join [Environment]::NewLine
    throw ("Нет полного набора файлов версии $($version):" + [Environment]::NewLine + $report + [Environment]::NewLine + 'Соберите: .\scripts\build_all.ps1 [-Core nuitka]')
}
$chosen = $complete[0]
if ($complete.Count -gt 1) {
    Write-Host ("Собраны обе сборки, выбрана более свежая: {0} ({1:g}); другую можно выбрать через -Core" -f $chosen.Kind, $chosen.Newest) -ForegroundColor Yellow
}
$assets = $chosen.Files
Write-Host ("Сборка: {0}, собрана {1:g}" -f $chosen.Kind, $chosen.Newest)
foreach ($asset in $assets) { Write-Host ('  {0} ({1:N1} МБ)' -f (Split-Path $asset -Leaf), ((Get-Item $asset).Length / 1MB)) }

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
Write-Host ('Описание: {0} строк' -f @($notes -split "\r?\n").Count)

# Релиз ставит тег на текущий коммит: он должен быть уже отправлен на GitHub.
$commit = (& git rev-parse HEAD).Trim()
$pushed = @(& git branch -r --contains $commit 2>$null | Where-Object { $_ -match 'origin/' })
if (-not $pushed) { throw "Коммит $commit не отправлен на GitHub: сначала git push" }
if (& git status --porcelain --untracked-files=no) { Write-Host 'Внимание: в рабочем каталоге есть незакоммиченные изменения' -ForegroundColor Yellow }
Write-Host "Коммит тега: $commit"

if ($DryRun) { Write-Host 'DryRun: релиз не публикуется'; return }

if (-not (Get-Command gh -ErrorAction SilentlyContinue)) { throw 'Не найден gh CLI: https://cli.github.com/' }
$tokens = Join-Path $root '.env.tokens'
if (Test-Path $tokens) {
    $token = Get-Content $tokens | ForEach-Object { if ($_ -match '^GITHUB_TOKEN_WRITE=(.+)$') { $Matches[1] } } | Select-Object -First 1
    if ($token) { $env:GH_TOKEN = $token }
}
if (-not $env:GH_TOKEN) {
    $ErrorActionPreference = 'Continue'
    & gh auth status *> $null
    $ErrorActionPreference = 'Stop'
    if ($LASTEXITCODE -ne 0) { throw 'Нет входа в GitHub: выполните gh auth login или добавьте GITHUB_TOKEN_WRITE в .env.tokens' }
}

$notesPath = Join-Path ([IO.Path]::GetTempPath()) "dno-tool-release-notes-$version.md"
[IO.File]::WriteAllText($notesPath, $notes + [Environment]::NewLine, (New-Object Text.UTF8Encoding($false)))
try {
    $ErrorActionPreference = 'Continue'
    & gh release view $tag --repo $Repo *> $null
    $exists = ($LASTEXITCODE -eq 0)
    $ErrorActionPreference = 'Stop'
    if ($exists) {
        if (-not $Replace) { throw "Релиз $tag уже есть на GitHub: для замены добавьте -Replace" }
        Write-Host "Удаление прежнего релиза $tag"
        & gh release delete $tag --repo $Repo --yes --cleanup-tag
        if ($LASTEXITCODE -ne 0) { throw "Не удалось удалить релиз $tag" }
    }
    & gh release create $tag --repo $Repo --target $commit --title $tag --notes-file $notesPath --latest @assets
    if ($LASTEXITCODE -ne 0) { throw "Не удалось создать релиз $tag" }
} finally {
    Remove-Item -LiteralPath $notesPath -ErrorAction SilentlyContinue
}
Write-Host "=== Релиз $tag опубликован ($($chosen.Kind))" -ForegroundColor Green
