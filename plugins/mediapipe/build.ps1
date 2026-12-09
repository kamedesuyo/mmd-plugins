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

    Write-Host "[build] Compiling x64\mmd-mediapipe.dll ..."
    & $compiler -std=c++17 -O3 -Wall -Wextra -static -shared -s -Isrc src/mmd_mediapipe.cpp -o x64/mmd-mediapipe.dll -lole32 -luuid -lmfplat -lmfreadwrite -lmfuuid -lshlwapi -lcomdlg32 -lavifil32 -lcomctl32 -lshell32
    if ($LASTEXITCODE) { throw 'Failed to build x64\mmd-mediapipe.dll' }
    Write-Host "[build] Built x64\mmd-mediapipe.dll"

    if ($Test) {
        New-Item -ItemType Directory -Force 'D_work' | Out-Null
        Write-Host "[test] Compiling D_work\test_mmd_mediapipe.exe ..."
        & $compiler -std=c++17 -O3 -Wall -Wextra -static -Isrc tests/test_mmd_mediapipe.cpp -o D_work/test_mmd_mediapipe.exe -lole32 -luuid -lmfplat -lmfreadwrite -lmfuuid -lshlwapi -lavifil32
        if ($LASTEXITCODE) { throw 'Failed to build test_mmd_mediapipe.exe' }
        Write-Host "[test] Running D_work\test_mmd_mediapipe.exe ..."
        & .\D_work\test_mmd_mediapipe.exe
        if ($LASTEXITCODE) { throw "Unit tests failed (exit=$LASTEXITCODE)" }
    }
} finally {
    Pop-Location
}
