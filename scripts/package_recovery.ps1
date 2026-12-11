# Проверка SHA-256 и отдельный архив среды восстановления для выпуска.
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'build_common.ps1')
$dir = Join-Path $DnoRoot 'dist\recovery'
& (Join-Path $DnoRoot '.venv\Scripts\python.exe') -X utf8 (Join-Path $DnoRoot 'scripts\build_recovery.py') --mode verify
if ($LASTEXITCODE) { throw 'Комплект Recovery не прошёл проверку' }
$version = Get-DnoVersion
$manifest = Join-Path $dir 'SHA256SUMS'
$lines = Get-Content -LiteralPath $manifest -Encoding ASCII
$files = @($manifest, (Join-Path $dir 'manifest.json'), (Join-Path $DnoRoot 'docs\RECOVERY.md'))
foreach ($name in 'recovery.efi', 'recovery.img', 'recovery.pub', 'packages.lock') {
    $file = Join-Path $dir $name
    $sum = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash
    if ($lines -notcontains "$sum  $name") { throw "SHA-256: $name" }
    $files += $file
}
$archive = Join-Path $DnoRoot "dist\dno-recovery-$version-x86_64.zip"
Compress-Archive -LiteralPath $files -DestinationPath $archive -Force
Get-FileHash -LiteralPath $archive -Algorithm SHA256 | Format-List
