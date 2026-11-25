<#
.SYNOPSIS
    Настраивает и собирает LZ Archiver (Qt 6 + llvm-mingw + Ninja).

.EXAMPLE
    .\scripts\build.ps1
    .\scripts\build.ps1 -ConsoleUI -BuildDir build-check
    .\scripts\build.ps1 -Clean -RunTests
#>
[CmdletBinding()]
param(
    [string]$BuildDir = "build",
    [ValidateSet("Release", "RelWithDebInfo", "Debug")]
    [string]$Config = "Release",
    [string]$QtRoot = "C:\Qt\6.11.1\llvm-mingw_64",
    [string]$ToolchainRoot = "C:\Qt\Tools\llvm-mingw1706_64",
    [string]$CMake = "C:\Qt\Tools\CMake_64\bin\cmake.exe",
    [string]$NinjaDir = "C:\Qt\Tools\Ninja",
    [switch]$ConsoleUI,
    [switch]$Clean,
    [switch]$RunTests
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$buildPath = Join-Path $root $BuildDir

if (-not (Test-Path $CMake)) { throw "cmake не найден: $CMake" }
if (-not (Test-Path (Join-Path $QtRoot "lib\cmake\Qt6\Qt6Config.cmake"))) {
    throw "Qt не найден: $QtRoot"
}

$prefix = @(
    (Join-Path $QtRoot "bin"),
    (Join-Path $ToolchainRoot "bin"),
    $NinjaDir,
    (Split-Path -Parent $CMake)
) -join ";"
$env:PATH = "$prefix;$env:PATH"

$generator = "Ninja"
$ninja = Join-Path $NinjaDir "ninja.exe"
if (-not (Test-Path $ninja)) {
    $generator = "NMake Makefiles"
}

if ($Clean -and (Test-Path $buildPath)) {
    Write-Host "Удаляю $buildPath" -ForegroundColor DarkYellow
    Remove-Item -Recurse -Force $buildPath
}

$cache = Join-Path $buildPath "CMakeCache.txt"
if (-not (Test-Path $cache)) {
    $configure = @(
        "-S", $root,
        "-B", $buildPath,
        "-G", $generator,
        "-DCMAKE_BUILD_TYPE=$Config",
        "-DCMAKE_PREFIX_PATH=$($QtRoot -replace '\\', '/')",
        "-DCMAKE_CXX_COMPILER=$((Join-Path $ToolchainRoot 'bin\clang++.exe') -replace '\\', '/')"
    )
    if ($ConsoleUI) { $configure += "-DLZA_CONSOLE_UI=ON" }
    Write-Host "Конфигурация: $BuildDir ($Config)" -ForegroundColor Cyan
    & $CMake @configure
    if ($LASTEXITCODE -ne 0) { throw "Конфигурация не удалась (код $LASTEXITCODE)" }
}

Write-Host "Сборка: $BuildDir" -ForegroundColor Cyan
& $CMake --build $buildPath
if ($LASTEXITCODE -ne 0) { throw "Сборка не удалась (код $LASTEXITCODE)" }

$bin = Join-Path $buildPath "bin"
Write-Host ""
Write-Host "Готово:" -ForegroundColor Green
Get-ChildItem $bin -Filter *.exe | ForEach-Object {
    "  {0}  ({1:N0} Б)" -f $_.Name, $_.Length
}

if ($RunTests) {
    Write-Host ""
    Write-Host "Тесты:" -ForegroundColor Cyan
    & (Join-Path $bin "lza_tests.exe")
    if ($LASTEXITCODE -ne 0) { throw "Тесты не прошли (код $LASTEXITCODE)" }
}
