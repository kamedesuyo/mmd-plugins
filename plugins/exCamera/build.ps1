param([switch]$Test)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $compiler = (Get-Command g++).Source
    $triple = & $compiler -dumpmachine
    if ($triple -notmatch '^x86_64-w64-mingw32') {
        throw "MinGW-w64 x64 g++ is required ($triple)"
    }

    New-Item -ItemType Directory -Force 'x64' | Out-Null

    Write-Host "[build] Compiling x64\mmd-exCamera.dll ..."
    & $compiler -std=c++17 -O2 -Wall -Wextra -Werror -static -shared -s -I../../include -Isrc src/mmd_exCamera.cpp -o x64/mmd-exCamera.dll -luser32 -lshell32
    if ($LASTEXITCODE) { throw 'Failed to build x64\mmd-exCamera.dll' }
    Write-Host "[build] Built x64\mmd-exCamera.dll"

    if ($Test) {
        New-Item -ItemType Directory -Force 'D_work' | Out-Null

        Write-Host "[test] Compiling D_work\test_mmd_exCamera.exe ..."
        & $compiler -std=c++17 -O2 -Wall -Wextra -Werror -static -I../../include -Isrc tests/test_mmd_exCamera.cpp -o D_work/test_mmd_exCamera.exe -luser32
        if ($LASTEXITCODE) { throw 'test_mmd_exCamera.exe build failed' }

        Write-Host "[test] Running D_work\test_mmd_exCamera.exe ..."
        & .\D_work\test_mmd_exCamera.exe
        if ($LASTEXITCODE) { throw "Unit tests failed (exit=$LASTEXITCODE)" }
    }
} finally {
    Pop-Location
}
