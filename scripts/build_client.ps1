<#
.SYNOPSIS
Сборка и тесты клиента C++/Qt 6 для разработки (Windows, MinGW): client\build, ядро берётся из .venv.

.DESCRIPTION
Настройка CMake, сборка и ctest. Перед сборкой проверяет Qt, MinGW и cmake в .venv. Дистрибутив
собирает build_win.ps1, а не этот скрипт.

.PARAMETER Config
Тип сборки: Debug (по умолчанию), Release или RelWithDebInfo.

.PARAMETER Target
Собрать только эти цели CMake (например tst_dialogs). Без параметра - всё.

.PARAMETER Test
Запустить только тесты ctest, чьи имена подходят под выражение (ctest -R), например dialogs.

.PARAMETER NoTests
Только собрать, тесты не запускать.

.EXAMPLE
.\scripts\build_client.ps1
Сборка Debug и все тесты.

.EXAMPLE
.\scripts\build_client.ps1 -Target tst_dialogs -Test tst_dialogs
Собрать и запустить один набор тестов.

.EXAMPLE
.\scripts\build_client.ps1 -Config Release -NoTests
Сборка Release без тестов.
#>
[CmdletBinding()]
param(
    [ValidateSet("Debug", "Release", "RelWithDebInfo")][string]$Config = "Debug",
    [string[]]$Target = @(),
    [string]$Test = "",
    [switch]$NoTests,
    [string]$QtDir = "D:\Qt\6.12.0\mingw_64",
    [string]$MinGWDir = "D:\Qt\Tools\mingw1310_64"
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot 'build_common.ps1')
$venv = Join-Path $DnoRoot ".venv\Scripts"
$build = Join-Path $DnoRoot "client\build"

Invoke-DnoMain 'build_client' {
    Write-Title "Клиент ($Config)"
    Assert-Checks 'окружение клиента' {
        New-Check "Qt 6 ($QtDir)" (Test-Path (Join-Path $QtDir 'bin\Qt6Core.dll')) 'Укажите каталог Qt: -QtDir <путь>\mingw_64'
        New-Check "MinGW ($MinGWDir)" (Test-Path (Join-Path $MinGWDir 'bin\g++.exe')) 'Укажите каталог MinGW: -MinGWDir <путь>'
        New-Check 'cmake и ninja в .venv' ((Test-Path (Join-Path $venv 'cmake.exe')) -and (Test-Path (Join-Path $venv 'ninja.exe'))) '.venv\Scripts\python -m pip install -r requirements.txt'
    }

    # Компилятор, DLL Qt и MinGW, cmake и ninja из .venv. Вариант сборки задаётся явно: кэш CMake помнит
    # прежние -D, и переносной клиент в client\build запускал бы ядро тестов на настоящем ~/.dno-tool.
    $env:PATH = "$MinGWDir\bin;$QtDir\bin;$venv;$env:PATH"
    Invoke-Step "Настройка CMake" {
        cmake -S (Join-Path $DnoRoot "client") -B $build -G Ninja `
            "-DCMAKE_PREFIX_PATH=$QtDir" "-DCMAKE_BUILD_TYPE=$Config" "-DCMAKE_CXX_COMPILER=$MinGWDir\bin\g++.exe" `
            "-DDNO_PORTABLE=OFF" "-DDNO_SPLIT_LAYOUT=OFF" @(Get-DnoVulkanArgs)
    }
    $targetArgs = @()
    if ($Target) { $targetArgs = @('--target') + $Target }
    $what = if ($Target) { "Сборка: $($Target -join ', ')" } else { 'Сборка' }
    Invoke-Step $what { cmake --build $build @targetArgs }

    if (-not $NoTests) {
        $testArgs = @('--test-dir', $build, '--output-on-failure')
        if ($Test) { $testArgs += @('-R', $Test) }
        $what = if ($Test) { "Тесты: $Test" } else { 'Тесты' }
        Invoke-Step $what { ctest @testArgs }
    }
    Write-Note "Клиент: $(Join-Path $build 'dno-tool.exe')"
}
