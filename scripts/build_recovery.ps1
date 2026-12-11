<#
.SYNOPSIS
Собрать DNO Recovery в dist\recovery, проверить в QEMU и опубликовать комплект.
.PARAMETER Distribution
Имя стенда WSL. По умолчанию dno-build.
.PARAMETER Check
Проверить окружение без сборки.
.PARAMETER Verify
Проверить готовые файлы, отпечаток сборщика и соответствие исходникам без запуска WSL.
.PARAMETER Test
Пересобрать образ и повторить проверки QEMU, даже если исходники не менялись.
.PARAMETER Update
Заново скачать пакеты и пересобрать базовую ОС, образы и проверки.
.PARAMETER Usb
Дополнительно создать ZIP для USB.
#>
[CmdletBinding(DefaultParameterSetName='normal')]
param(
    [string]$Distribution = 'dno-build',
    [Parameter(ParameterSetName='check')][switch]$Check,
    [Parameter(ParameterSetName='verify')][switch]$Verify,
    [Parameter(ParameterSetName='test')][switch]$Test,
    [Alias('Clean')][Parameter(ParameterSetName='update')][switch]$Update,
    [switch]$Usb
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'build_common.ps1')
Invoke-DnoMain 'build_recovery' {
    if ($Check) {
        Assert-Checks 'стенд DNO Recovery' { Get-RecoveryBuildChecks $Distribution } -Detailed
        return
    }
    $mode = if ($Update) { 'update' } elseif ($Test) { 'test' } elseif ($Verify) { 'verify' } else { 'normal' }
    Invoke-RecoveryBuild $Distribution $mode
    if ($Usb) { & (Join-Path $PSScriptRoot 'package_recovery.ps1') }
}
