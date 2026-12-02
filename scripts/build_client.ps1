# Сборка и тесты клиента C++/Qt6 (Windows, MinGW).
#   .\scripts\build_client.ps1                 # Debug, сборка и ctest
#   .\scripts\build_client.ps1 -Config Release -NoTests
param(
    [string]$QtDir = "D:\Qt\6.12.0\mingw_64",
    [string]$MinGWDir = "D:\Qt\Tools\mingw1310_64",
    [ValidateSet("Debug", "Release", "RelWithDebInfo")]
    [string]$Config = "Debug",
    [switch]$NoTests
)

# Внешние программы пишут предупреждения в stderr: в PowerShell 5.1 при "Stop" это
# прерывало бы сборку. Итог проверяется только по коду возврата.
$ErrorActionPreference = "Continue"
$root = Split-Path -Parent $PSScriptRoot
$venv = Join-Path $root ".venv\Scripts"
$build = Join-Path $root "client\build"

foreach ($path in @($QtDir, $MinGWDir, (Join-Path $venv "cmake.exe"))) {
    if (-not (Test-Path $path)) { throw "Не найдено: $path" }
}

# Компилятор, DLL Qt и MinGW, cmake и ninja из .venv.
$env:PATH = "$MinGWDir\bin;$QtDir\bin;$venv;$env:PATH"

& cmake -S (Join-Path $root "client") -B $build -G Ninja `
    "-DCMAKE_PREFIX_PATH=$QtDir" "-DCMAKE_BUILD_TYPE=$Config" `
    "-DCMAKE_CXX_COMPILER=$MinGWDir\bin\g++.exe"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& cmake --build $build
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if (-not $NoTests) {
    Push-Location $build
    try {
        & ctest --output-on-failure
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally {
        Pop-Location
    }
}
