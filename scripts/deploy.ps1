<#
.SYNOPSIS
    Готовит переносимый каталог dist\ с приложением и библиотеками Qt.

.EXAMPLE
    .\scripts\deploy.ps1
    .\scripts\deploy.ps1 -BuildDir build -Output dist
#>
[CmdletBinding()]
param(
    [string]$BuildDir = "build",
    [string]$Output = "dist",
    [string]$QtRoot = "C:\Qt\6.11.1\llvm-mingw_64",
    [switch]$NoZip
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$bin = Join-Path (Join-Path $root $BuildDir) "bin"
$target = Join-Path $root $Output

if (-not (Test-Path (Join-Path $bin "LzArchiver.exe"))) {
    throw "Сначала соберите проект: .\scripts\build.ps1"
}

$windeployqt = Join-Path $QtRoot "bin\windeployqt.exe"
if (-not (Test-Path $windeployqt)) { throw "windeployqt не найден: $windeployqt" }

if (Test-Path $target) {
    Write-Host "Очищаю $target" -ForegroundColor DarkYellow
    Remove-Item -Recurse -Force $target
}
New-Item -ItemType Directory -Force -Path $target | Out-Null

Copy-Item (Join-Path $bin "LzArchiver.exe") $target
if (Test-Path (Join-Path $bin "lzatool.exe")) {
    Copy-Item (Join-Path $bin "lzatool.exe") $target
}
foreach ($name in @("README.md")) {
    $source = Join-Path $root $name
    if (Test-Path $source) { Copy-Item $source $target }
}
$docs = Join-Path $root "docs"
if (Test-Path $docs) {
    Copy-Item $docs (Join-Path $target "docs") -Recurse
}

$env:PATH = (Join-Path $QtRoot "bin") + ";" + $env:PATH
$qmlDir = (Join-Path $root "qml") -replace '\\', '/'

Write-Host "windeployqt: $target" -ForegroundColor Cyan
# Без --release: на этой сборке Qt явный флаг приводит к тому, что плагины
# (собранные с отладочной информацией) отбрасываются как debug.
& $windeployqt --no-translations --no-system-d3d-compiler `
    --qmldir $qmlDir (Join-Path $target "LzArchiver.exe")
if ($LASTEXITCODE -ne 0) { throw "windeployqt завершился с кодом $LASTEXITCODE" }

$size = (Get-ChildItem $target -Recurse -File | Measure-Object Length -Sum).Sum
Write-Host ("Развёрнуто: {0} ({1:N1} МиБ)" -f $target, ($size / 1MB)) -ForegroundColor Green

if (-not $NoZip) {
    $zip = Join-Path $root "$Output.zip"
    if (Test-Path $zip) { Remove-Item -Force $zip }
    $tar = Get-Command tar.exe -ErrorAction SilentlyContinue
    if ($tar) {
        # bsdtar устойчивее к кратковременным блокировкам файлов антивирусом,
        # чем Compress-Archive (тот падает с "used by another process").
        Push-Location $root
        try {
            & $tar.Source -a -c -f "$Output.zip" -C $Output .
            if ($LASTEXITCODE -ne 0) { throw "tar завершился с кодом $LASTEXITCODE" }
        } finally {
            Pop-Location
        }
    } else {
        Compress-Archive -Path (Join-Path $target "*") -DestinationPath $zip `
            -CompressionLevel Optimal
    }
    Write-Host ("Архив для переноса: {0} ({1:N1} МиБ)" -f $zip, ((Get-Item $zip).Length / 1MB)) `
        -ForegroundColor Green
}

Write-Host ""
Write-Host "Проверка: $Output\LzArchiver.exe --self-test" -ForegroundColor Cyan
