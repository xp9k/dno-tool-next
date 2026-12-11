<#
.SYNOPSIS
Выпуск на GitHub: релиз vX.Y.Z с двумя zip Windows, двумя RPM (МОС 12, МОС 13) и RPM агента хоста.

.DESCRIPTION
Порядок: проверки (описание, git, вход в GitHub, нет ли уже такого релиза) -> сборка (с -Build) ->
поиск файлов -> сводка -> подтверждение -> публикация. Всё, что может помешать, проверяется до
долгой сборки.

Файлы: dno-tool-<версия>-windows.zip, -windows-portable.zip, dno-tool-<версия>-1.mos12|mos13.x86_64.rpm
(их имена ищет обновление программы, core/services/updater.py) и dno-agent-<версия>-1.noarch.rpm. Какая сборка есть, скрипт находит сам:
полный набор текущей версии в dist (PyInstaller) или в dist\nuitka и dist\rpm-nuitka (Nuitka); если полных
наборов два, берётся более свежий. Сборка старше последнего коммита - предупреждение в сводке.

Описание релиза: файл -NotesFile, раздел "## [X.Y.Z]" файла CHANGELOG.md или build\release-notes-<версия>.md.
Если описания нет, скрипт пишет туда черновик из коммитов после прошлого тега и останавливается: перепишите
его, удалите первую строку-комментарий (метку черновика) и запустите скрипт снова.
Таблица "### Файлы" с именами файлов и строкой установки
добавляется к описанию сама, если её там нет.

Вход в GitHub: GITHUB_TOKEN_WRITE из файла .env.tokens в корне (в git не входит), иначе вход gh CLI
(gh auth login). Тег ставится на текущий коммит, он должен быть отправлен на GitHub.

.PARAMETER Build
Сначала собрать всё (build_all.ps1 с выбранным -Core).

.PARAMETER Core
Какую сборку публиковать: auto (найти самому), pyinstaller или nuitka. Для -Build обязателен явный выбор.

.PARAMETER DryRun
Всё проверить и показать сводку, ничего не публикуя (с -Build - только проверить окружение сборки).

.PARAMETER Replace
Заменить уже опубликованный релиз этой версии.

.PARAMETER Yes
Не спрашивать подтверждения (обязателен, когда скрипт запущен без консоли).

.PARAMETER Auto
Без участия человека: если готового описания нет (или есть только черновик), описанием становятся заголовки
коммитов после прошлого тега; подтверждение не спрашивается. Проверки (коммит отправлен, вход в GitHub,
релиз ещё не опубликован, полный набор файлов) остаются.

.PARAMETER WithRecovery
Добавить проверенный архив DNO Recovery из dist (scripts/package_recovery.ps1).

.PARAMETER NotesFile
Файл описания релиза (Markdown).

.PARAMETER Repo
Репозиторий GitHub.

.EXAMPLE
.\scripts\release.ps1 -DryRun
Проверить всё и показать, что будет опубликовано.

.EXAMPLE
.\scripts\release.ps1
Опубликовать собранное. Первый запуск без описания создаёт черновик build\release-notes-<версия>.md.

.EXAMPLE
.\scripts\release.ps1 -Build -Core nuitka -NotesFile notes.md
Собрать всё с ядром Nuitka и опубликовать.

.EXAMPLE
.\scripts\release.ps1 -Build -Core nuitka -Auto
Полностью сам: сборка, описание из коммитов, публикация без вопросов.

.EXAMPLE
.\scripts\release.ps1 -Replace -Yes -NotesFile notes.md
Заменить опубликованный релиз без вопросов.
#>
[CmdletBinding()]
param(
    [switch]$Build,
    [switch]$WithRecovery,
    [ValidateSet('auto', 'pyinstaller', 'nuitka')][string]$Core = 'auto',
    [switch]$DryRun,
    [switch]$Replace,
    [switch]$Yes,
    [switch]$Auto,
    [string]$NotesFile = '',
    [string]$Repo = 'xp9k/dno-tool-next'
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'build_common.ps1')
$root = $DnoRoot
Set-Location $root

# Вывод git и gh без исключений: код возврата проверяет вызывающий. Их вывод - UTF-8, а PowerShell
# читает вывод программ в кодировке консоли (cp866): без смены русские заголовки коммитов искажаются.
function Invoke-Quiet([scriptblock]$action) {
    $previous = $ErrorActionPreference
    $encoding = [Console]::OutputEncoding
    $ErrorActionPreference = 'Continue'
    [Console]::OutputEncoding = $DnoUtf8
    try { & $action 2>$null } finally { $ErrorActionPreference = $previous; [Console]::OutputEncoding = $encoding }
}

# Описание: -NotesFile, раздел CHANGELOG.md или черновик build\release-notes-<версия>.md.
# Черновик готов, когда из него убрана первая строка-комментарий (DraftMarker).
$DraftMarker = '<!-- Черновик описания'
function Read-Notes([string]$version) {
    $draftPath = Join-Path $root "build\release-notes-$version.md"
    if ($NotesFile) {
        if (-not (Test-Path -LiteralPath $NotesFile -PathType Leaf)) { throw "Нет файла описания: $NotesFile" }
        $path = (Resolve-Path -LiteralPath $NotesFile).Path
        $text = (Get-Content -LiteralPath $path -Encoding UTF8 -Raw).Trim()
        return [pscustomobject]@{ Text = $text; Source = $path.Replace($root + '\', ''); Path = $path; Draft = $text.Contains($DraftMarker) }
    }
    $changelog = Join-Path $root 'CHANGELOG.md'
    if (Test-Path $changelog) {
        $lines = @(); $inside = $false
        foreach ($line in Get-Content $changelog -Encoding UTF8) {
            if ($line.StartsWith("## [$version]")) { $inside = $true; continue }
            if ($inside -and $line.StartsWith('## [')) { break }
            if ($inside) { $lines += $line }
        }
        $text = ($lines -join "`n").Trim()
        if ($text) { return [pscustomobject]@{ Text = $text; Source = "CHANGELOG.md, раздел [$version]"; Path = $changelog; Draft = $false } }
    }
    if (Test-Path -LiteralPath $draftPath) {
        $text = (Get-Content -LiteralPath $draftPath -Encoding UTF8 -Raw).Trim()
        return [pscustomobject]@{ Text = $text; Source = $draftPath.Replace($root + '\', ''); Path = $draftPath; Draft = $text.Contains($DraftMarker) }
    }
    $null
}

# Описание из заголовков коммитов после прошлого тега, кроме коммитов смены версии.
function Get-CommitNotes([string]$tag) {
    $previousTag = (Invoke-Quiet { git describe --tags --abbrev=0 --exclude $tag HEAD }) | Select-Object -First 1
    $range = if ($previousTag) { "$previousTag..HEAD" } else { 'HEAD' }
    $subjects = @(Invoke-Quiet { git log --no-merges --format=%s $range } | Where-Object { $_ -and $_ -notmatch '^Версия \d' })
    [pscustomobject]@{ Since = $previousTag; Lines = @('### Изменения', '') + @($subjects | ForEach-Object { "- $_" }) }
}

# Черновик описания для правки человеком: первая строка - метка черновика.
function Write-NotesDraft([string]$version, [string]$tag) {
    $commits = Get-CommitNotes $tag
    $since = if ($commits.Since) { " после $($commits.Since)" } else { '' }
    $body = @("$DraftMarker $tag из коммитов$since. Перепишите для пользователей, разделите на Новое и Исправления, затем удалите эту строку. -->", '') + $commits.Lines
    $path = Join-Path $root "build\release-notes-$version.md"
    New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
    [IO.File]::WriteAllText($path, ($body -join "`r`n") + "`r`n", $DnoUtf8)
    $path
}

# Таблица файлов и строка установки в конце описания.
function Add-FilesTable([string]$notes, [System.Collections.Specialized.OrderedDictionary]$files) {
    if ($notes -match '(?m)^###\s+Файлы') { return $notes }
    $labels = [ordered]@{ windows = 'Windows 10/11 x64'; portable = 'Windows, переносная'; mos12 = 'МОС 12'; mos13 = 'МОС 13'; agent = 'Агент хоста (МОС 12 и 13)' }
    if ($files.Contains('recovery')) { $labels['recovery'] = 'DNO Recovery (UEFI x86-64)' }
    $rows = @('### Файлы', '', '| Система | Файл |', '|---|---|')
    foreach ($key in $labels.Keys) { $rows += '| {0} | `{1}` |' -f $labels[$key], (Split-Path $files[$key] -Leaf) }
    $rows += ''
    $rows += 'Windows: распаковать и запустить `dno-tool.exe` (или обновить из «О программе»). МОС: `sudo dnf install ./<файл>.rpm`.'
    $notes + "`n`n" + ($rows -join "`n")
}

Invoke-DnoMain 'release' {
    $version = Get-DnoVersion
    $tag = "v$version"
    if ($Build -and $Core -eq 'auto') { throw 'Для -Build укажите, чем собирать ядро: -Core pyinstaller или -Core nuitka' }
    Write-Title "Выпуск $tag ($Repo)"

    # 1. Всё, что не требует сборки.
    $notes = Read-Notes $version
    $created = $false
    if ($Auto -and (-not $notes -or $notes.Draft -or -not $notes.Text)) {
        # Готового описания нет: -Auto берёт заголовки коммитов как есть, без черновика.
        $commits = Get-CommitNotes $tag
        $notes = [pscustomobject]@{ Text = ($commits.Lines -join "`n").Trim(); Source = 'заголовки коммитов (-Auto)'; Path = ''; Draft = $false }
        if ($commits.Lines.Count -le 2) { $notes.Text = '' }
    }
    if (-not $notes) {
        Write-NotesDraft $version $tag | Out-Null
        $notes = Read-Notes $version
        $created = $true
    }
    $commit = (Invoke-Quiet { git rev-parse HEAD }).Trim()
    $subject = (Invoke-Quiet { git log -1 --format=%s }).Trim()
    $pushed = @(Invoke-Quiet { git branch -r --contains $commit } | Where-Object { $_ -match 'origin/' }).Count -gt 0
    $dirty = [bool](Invoke-Quiet { git status --porcelain --untracked-files=no })
    $gh = [bool](Get-Command gh -ErrorAction SilentlyContinue)
    $tokens = Join-Path $root '.env.tokens'
    if (Test-Path $tokens) {
        $token = Get-Content $tokens | ForEach-Object { if ($_ -match '^GITHUB_TOKEN_WRITE=(.+)$') { $Matches[1] } } | Select-Object -First 1
        if ($token) { $env:GH_TOKEN = $token }
    }
    $signedIn = $gh -and (Test-Command { gh auth status })
    $exists = $signedIn -and (Test-Command { gh release view $tag --repo $Repo })

    Assert-Checks 'выпуск' {
        if ($created) {
            New-Check 'Описание релиза' $false "Создан черновик из коммитов: $($notes.Source). Перепишите его, удалите первую строку-комментарий и запустите скрипт снова"
        } elseif ($notes.Draft) {
            New-Check "Описание: $($notes.Source)" $false 'Это ещё черновик: когда описание готово, удалите его первую строку-комментарий'
        } elseif (-not $notes.Text) {
            New-Check "Описание: $($notes.Source)" $false 'Файл пустой'
        } else {
            New-Check "Описание: $($notes.Source)" $true
        }
        New-Check "Коммит $($commit.Substring(0, 7)) отправлен на GitHub" $pushed 'git push (если он уже отправлен с другой машины - git fetch)'
        if ($dirty) { New-Check 'Незакоммиченные изменения' $false 'Сборка Linux берёт и незакоммиченные файлы, а тег ставится на коммит: лучше закоммитить' -Warning }
        New-Check 'gh CLI' $gh 'Установите https://cli.github.com/'
        if ($gh) { New-Check 'Вход в GitHub' $signedIn 'gh auth login или GITHUB_TOKEN_WRITE=... в файле .env.tokens' }
        if ($exists -and $Replace) {
            New-Check "Релиз $tag уже опубликован: будет заменён (-Replace)" $false -Warning
        } elseif ($signedIn) {
            New-Check "Релиз $tag ещё не опубликован" (-not $exists) 'Поднимите версию в protocol\__init__.py или замените релиз: -Replace'
        }
    }

    # 2. Сборка.
    if ($Build) {
        $buildArgs = @{ Core = $Core }
        if ($DryRun) { $buildArgs.Check = $true }
        & (Join-Path $PSScriptRoot 'build_all.ps1') @buildArgs
        if ($DryRun) { Write-Done 'DryRun: сборка не запускалась, окружение готово'; return }
    }

    # 3. Файлы: все четыре обязательны, иначе какая-то система осталась бы без обновления.
    $candidates = if ($Core -eq 'auto') { @('pyinstaller', 'nuitka') } else { @($Core) }
    $sets = @($candidates | ForEach-Object {
        $files = Get-DnoReleaseFiles $_ $version
        $missing = @($files.Values | Where-Object { -not (Test-Path -LiteralPath $_ -PathType Leaf) })
        $times = @($files.Values | Where-Object { Test-Path -LiteralPath $_ } | ForEach-Object { (Get-Item -LiteralPath $_).LastWriteTime })
        [pscustomobject]@{
            Kind = $_; Files = $files; Missing = $missing
            Newest = ($times | Measure-Object -Maximum).Maximum; Oldest = ($times | Measure-Object -Minimum).Minimum
        }
    })
    $complete = @($sets | Where-Object { -not $_.Missing } | Sort-Object Newest -Descending)
    if (-not $complete) {
        foreach ($set in $sets) {
            Write-Line "Сборка $($set.Kind), нет файлов:" Red
            $set.Missing | ForEach-Object { Write-Line "  $($_.Replace($root + '\', ''))" }
        }
        $hint = '.\scripts\build_all.ps1'
        if ($Core -eq 'pyinstaller') { $hint += ' -Core pyinstaller' }
        throw "Нет полного набора файлов версии $version. Соберите: $hint (или добавьте -Build -Core ...)"
    }
    $chosen = $complete[0]
    if ($WithRecovery) {
        $archive = Join-Path $root "dist\dno-recovery-$version-x86_64.zip"
        if (-not (Test-Path -LiteralPath $archive -PathType Leaf)) {
            throw "Соберите архив Recovery: scripts\package_recovery.ps1"
        }
        $chosen.Files['recovery'] = $archive
    }
    if ($complete.Count -gt 1) { Write-Warn "собраны обе сборки, выбрана более свежая: $($chosen.Kind); другую можно выбрать через -Core" }
    $commitTime = [DateTimeOffset]::FromUnixTimeSeconds([long](Invoke-Quiet { git log -1 --format=%ct })).LocalDateTime

    # 4. Сводка и подтверждение.
    $text = Add-FilesTable $notes.Text $chosen.Files
    $notesPath = Join-Path $root "build\release-notes-$version-final.md"
    New-Item -ItemType Directory -Force (Split-Path $notesPath) | Out-Null
    [IO.File]::WriteAllText($notesPath, $text + "`n", $DnoUtf8)

    Write-Title 'Сводка'
    Write-Line "  Релиз:     $tag в $Repo$(if ($exists) { ' (заменит опубликованный)' })"
    Write-Line "  Коммит:    $($commit.Substring(0, 7)) $subject"
    Write-Line ('  Сборка:    {0}, собрана {1:g}' -f $chosen.Kind, $chosen.Newest)
    Write-Line "  Описание:  $($notesPath.Replace($root + '\', ''))"
    Write-Artifacts 'Файлы:' @($chosen.Files.Values)
    if ($chosen.Oldest -lt $commitTime) {
        Write-Warn ('часть файлов собрана {0:g}, раньше последнего коммита ({1:g}): в них может не быть последних правок' -f $chosen.Oldest, $commitTime)
    }
    Write-Line ''
    Write-Line 'Описание (начало):' Green
    $preview = @($text -split "\r?\n")
    $preview | Select-Object -First 12 | ForEach-Object { Write-Line "  $_" Gray }
    if ($preview.Count -gt 12) { Write-Line "  ... ещё $($preview.Count - 12) строк" DarkGray }
    Write-Line ''

    if ($DryRun) { Write-Done 'DryRun: релиз не публикуется'; return }
    $question = if ($exists) { "Удалить опубликованный $tag и опубликовать заново?" } else { "Опубликовать $tag?" }
    if (-not (Confirm-Step $question ([bool]($Yes -or $Auto)))) { Write-Warn 'отменено, ничего не опубликовано'; return }

    # 5. Публикация.
    if ($exists) {
        Invoke-Step "Удаление прежнего релиза $tag" { gh release delete $tag --repo $Repo --yes --cleanup-tag }
    }
    $assets = @($chosen.Files.Values)
    Invoke-Step "Публикация $tag ($($chosen.Kind))" {
        gh release create $tag --repo $Repo --target $commit --title $tag --notes-file $notesPath --latest @assets
    }
    $url = (Invoke-Quiet { gh release view $tag --repo $Repo --json url -q .url }) | Select-Object -First 1
    Write-Done "Релиз $tag опубликован: $url"
}
