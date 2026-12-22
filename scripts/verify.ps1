<#
.SYNOPSIS
    Сквозная проверка: сжатие -> список -> проверка целостности -> распаковка ->
    сравнение хешей.

.DESCRIPTION
    Создаёт временный набор файлов (текст, бинарные данные, кириллические имена,
    пустой файл, пустой каталог), прогоняет все уровни через lzatool и проверяет,
    что распакованное дерево побайтно совпадает с исходным.

.EXAMPLE
    .\scripts\verify.ps1
    .\scripts\verify.ps1 -BuildDir build-check -Keep
#>
[CmdletBinding()]
param(
    [string]$BuildDir = "build",
    [string[]]$Levels = @("store", "fast", "balanced", "maximum"),
    [string]$QtRoot = "C:\Qt\6.11.1\llvm-mingw_64",
    [string]$WorkDir = "",
    [string]$Redundancy = "high",
    [switch]$Keep
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$tool = Join-Path (Join-Path $root $BuildDir) "bin\lzatool.exe"
if (-not (Test-Path $tool)) { throw "lzatool не найден: $tool (соберите проект)" }

# llvm-mingw runtime DLL (libc++, libunwind) поставляется вместе с Qt.
$env:PATH = (Join-Path $QtRoot "bin") + ";" + $env:PATH

if ([string]::IsNullOrWhiteSpace($WorkDir)) {
    $WorkDir = Join-Path ([System.IO.Path]::GetTempPath()) ("lza_verify_" + [guid]::NewGuid().ToString("N"))
}
$source = Join-Path $WorkDir "input"
$output = Join-Path $WorkDir "output"
New-Item -ItemType Directory -Force -Path (Join-Path $source "nested"), (Join-Path $source "empty") | Out-Null

$text = New-Object System.Text.StringBuilder
for ($i = 0; $i -lt 3000; $i++) {
    [void]$text.AppendLine("строка $i — повторяющийся текст для проверки LZ-совпадений")
}
[System.IO.File]::WriteAllText((Join-Path $source "text.txt"), $text.ToString(), [System.Text.Encoding]::UTF8)

$rng = New-Object System.Random 2026
$noise = New-Object byte[] (768 * 1024)
$rng.NextBytes($noise)
[System.IO.File]::WriteAllBytes((Join-Path $source "noise.bin"), $noise)
[System.IO.File]::WriteAllText((Join-Path $source "nested\файл.txt"), "кириллическое имя`n", [System.Text.Encoding]::UTF8)
[System.IO.File]::WriteAllBytes((Join-Path $source "empty.dat"), [byte[]]@())

$inputs = Get-ChildItem $source -Force | ForEach-Object { $_.FullName }
$expected = Get-ChildItem -Recurse -File $source | ForEach-Object {
    [pscustomobject]@{
        Relative = $_.FullName.Substring($source.Length)
        Hash     = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
    }
} | Sort-Object Relative

$failed = 0
foreach ($level in $Levels) {
    $archive = Join-Path $WorkDir "$level.lza"
    $restored = Join-Path $output $level
    Write-Host "== $level ==" -ForegroundColor Cyan

    & $tool compress -l $level -t 4 -o $archive @inputs | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Host "  compress: FAIL" -ForegroundColor Red; $failed++; continue }

    & $tool list $archive | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Host "  list: FAIL" -ForegroundColor Red; $failed++; continue }

    & $tool verify $archive --quick | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Host "  verify --quick: FAIL" -ForegroundColor Red; $failed++; continue }

    & $tool verify $archive | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Host "  verify: FAIL" -ForegroundColor Red; $failed++; continue }

    & $tool extract $archive -d $restored | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Host "  extract: FAIL" -ForegroundColor Red; $failed++; continue }

    $actual = Get-ChildItem -Recurse -File $restored | ForEach-Object {
        [pscustomobject]@{
            Relative = $_.FullName.Substring($restored.Length)
            Hash     = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
        }
    } | Sort-Object Relative

    $diff = Compare-Object $expected $actual -Property Relative, Hash
    if ($diff) {
        Write-Host "  содержимое не совпало:" -ForegroundColor Red
        $diff | Select-Object -First 10 | Format-Table -AutoSize | Out-String | Write-Host
        $failed++
        continue
    }

    $dirs = (Get-ChildItem -Recurse -Directory $restored).Count
    $archiveSize = (Get-Item $archive).Length
    Write-Host ("  OK: {0} файлов, {1} каталогов, архив {2:N0} Б" -f `
        $actual.Count, $dirs, $archiveSize) -ForegroundColor Green
}

# Избыточность: архив с чётностью, порча одного сектора, исправление при чтении
# и перезапись чётности командой repair.
if ($Redundancy -ne "off") {
    Write-Host "== избыточность: $Redundancy ==" -ForegroundColor Cyan
    $archive = Join-Path $WorkDir "redundancy.lza"
    $restored = Join-Path $output "redundancy"

    & $tool compress -l balanced -t 4 --redundancy $Redundancy -o $archive @inputs | Out-Null
    if ($LASTEXITCODE -ne 0) {
        Write-Host "  compress: FAIL" -ForegroundColor Red
        $failed++
    } else {
        # Портим сплошную дыру 16 КиБ по границе сектора 4Кн в середине кадров:
        # полосовое перемежение должно размазать её по всем пачкам кадра.
        $bytes = [System.IO.File]::ReadAllBytes($archive)
        $offset = [int]([math]::Floor($bytes.Length / 2 / 4096) * 4096)
        $count = [math]::Min(16384, $bytes.Length - $offset)
        for ($i = 0; $i -lt $count; $i++) { $bytes[$offset + $i] = $bytes[$offset + $i] -bxor 0x5A }
        [System.IO.File]::WriteAllBytes($archive, $bytes)

        & $tool verify $archive | Out-Null
        if ($LASTEXITCODE -ne 0) { Write-Host "  verify повреждённого: FAIL" -ForegroundColor Red; $failed++ }
        else {
            & $tool extract $archive -d $restored | Out-Null
            if ($LASTEXITCODE -ne 0) { Write-Host "  extract: FAIL" -ForegroundColor Red; $failed++ }
            else {
                $actual = Get-ChildItem -Recurse -File $restored | ForEach-Object {
                    [pscustomobject]@{
                        Relative = $_.FullName.Substring($restored.Length)
                        Hash     = (Get-FileHash $_.FullName -Algorithm SHA256).Hash
                    }
                } | Sort-Object Relative

                $diff = Compare-Object $expected $actual -Property Relative, Hash
                if ($diff) {
                    Write-Host "  содержимое после восстановления не совпало" -ForegroundColor Red
                    $failed++
                } else {
                    & $tool repair $archive | Out-Null
                    if ($LASTEXITCODE -ne 0) { Write-Host "  repair: FAIL" -ForegroundColor Red; $failed++ }
                    else {
                        & $tool verify $archive | Out-Null
                        if ($LASTEXITCODE -ne 0) { Write-Host "  verify после repair: FAIL" -ForegroundColor Red; $failed++ }
                        else {
                            Write-Host "  OK: дыра 16 КиБ исправлена, чётность восстановлена" -ForegroundColor Green
                        }
                    }
                }
            }
        }
    }
}

if (-not $Keep) {
    Remove-Item -Recurse -Force $WorkDir
} else {
    Write-Host "Рабочий каталог: $WorkDir"
}

if ($failed -ne 0) {
    throw "Проверка не пройдена: $failed уровень(ей) с ошибками"
}
Write-Host "Все уровни прошли сквозную проверку." -ForegroundColor Green
