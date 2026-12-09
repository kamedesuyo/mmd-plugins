param([switch]$Test)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $compiler = (Get-Command g++).Source
    $triple = & $compiler -dumpmachine
    if ($triple -notmatch '^x86_64-w64-mingw32') { throw "MinGW-w64 x64 g++ is required ($triple)" }

    New-Item -ItemType Directory -Force "x64/plugins" | Out-Null
    $resource = Join-Path ([IO.Path]::GetTempPath()) ("mmd-smear-" + [guid]::NewGuid() + ".o")
    try {
        & windres --codepage=65001 -Isrc -O coff src/smear_menu.rc $resource
        if ($LASTEXITCODE) { throw 'Failed to compile resource file' }
        & $compiler -std=c++17 -O2 -static -shared -s -Isrc src/smear_plugin.cpp $resource -o "x64/plugins/mmd-animeblur.dll" -ldxguid -luuid -lcomctl32 -lgdi32
        if ($LASTEXITCODE) { throw 'Failed to build x64\plugins\mmd-animeblur.dll' }
        Write-Host "Built x64\plugins\mmd-animeblur.dll"
    } finally {
        if (Test-Path -LiteralPath $resource) { Remove-Item -LiteralPath $resource }
    }

    if ($Test) {
        New-Item -ItemType Directory -Force "D_work/test" | Out-Null
        & $compiler -std=c++17 -O2 -static -Isrc tests/test_smear.cpp -o "D_work/test/test_smear.exe" -ldxguid -luuid
        if ($LASTEXITCODE) { throw 'Failed to build test_smear.exe' }
        & ".\D_work\test\test_smear.exe"
        if ($LASTEXITCODE) { throw 'Unit tests failed' }
    }
} finally {
    Pop-Location
}
