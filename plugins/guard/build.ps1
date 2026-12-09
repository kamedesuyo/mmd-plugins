param([switch]$Test)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $compiler = (Get-Command g++).Source
    $triple = & $compiler -dumpmachine
    if ($triple -notmatch '^x86_64-w64-mingw32') {
        throw "MinGW-w64 x64 g++ is required ($triple)"
    }

    $loaderInclude = Join-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) 'include'
    if (-not (Test-Path -LiteralPath (Join-Path $loaderInclude 'mmd_d3d9_plugin.h'))) {
        throw "mmd_d3d9_plugin.h not found at $loaderInclude"
    }

    New-Item -ItemType Directory -Force 'x64' | Out-Null

    Write-Host "[build] Compiling x64\mmd-guard.dll ..."
    & $compiler -std=c++17 -O2 -Wall -Wextra -Werror -static -shared -s `
        "-I$loaderInclude" -Isrc src/mmd_guard.cpp `
        -o x64/mmd-guard.dll -lcomctl32 -lshell32
    if ($LASTEXITCODE) { throw 'Failed to build x64\mmd-guard.dll' }
    Write-Host "[build] Built x64\mmd-guard.dll"

    if ($Test) {
        New-Item -ItemType Directory -Force 'D_work' | Out-Null
        Write-Host "[test] Compiling D_work\test_mmd_guard.exe ..."
        & $compiler -std=c++17 -O2 -Wall -Wextra -Werror -static -municode `
            "-I$loaderInclude" -Isrc tests/test_mmd_guard.cpp `
            -o D_work/test_mmd_guard.exe -lcomctl32 -lshell32
        if ($LASTEXITCODE) { throw 'Failed to build D_work\test_mmd_guard.exe' }

        Write-Host "[test] Running D_work\test_mmd_guard.exe ..."
        & .\D_work\test_mmd_guard.exe
        if ($LASTEXITCODE) { throw "Unit tests failed (exit=$LASTEXITCODE)" }
        Write-Host "[test] All tests passed!"
    }
} finally {
    Pop-Location
}
