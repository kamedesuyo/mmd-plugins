param([switch]$Test)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $compiler = (Get-Command g++).Source
    $triple = & $compiler -dumpmachine
    if ($triple -notmatch '^x86_64-w64-mingw32') { throw "MinGW-w64 x64 g++ is required ($triple)" }
    $out = if ($Test) { 'D_work/gpu' } else { '.' }
    New-Item -ItemType Directory -Force "$out/x64" | Out-Null
    $resource = Join-Path ([IO.Path]::GetTempPath()) ("frame-drop-" + [guid]::NewGuid() + ".o")
    try {
        & windres --codepage=65001 -Isrc -O coff src/frame_drop.rc $resource
        if ($LASTEXITCODE) { throw 'Failed to compile resource file' }
        & $compiler -std=c++17 -O2 -static -shared -s -Isrc src/frame_drop.cpp $resource -o "$out/x64/d3d9.dll" -ldxguid -luuid -lcomctl32 -lgdi32
        if ($LASTEXITCODE) { throw 'Failed to build x64\d3d9.dll' }
    } finally {
        if (Test-Path -LiteralPath $resource) { Remove-Item -LiteralPath $resource }
    }
    if ($Test) {
        & $compiler -std=c++17 -O2 -static -Isrc tests/test_frame_drop.cpp -o "$out/test_frame_drop.exe" -ldxguid -luuid -ld3dcompiler
        if ($LASTEXITCODE) { throw 'Failed to build test_frame_drop.exe' }
        Push-Location $out
        try {
            & .\test_frame_drop.exe
            if ($LASTEXITCODE) { throw 'GPU verification failed' }
        } finally { Pop-Location }
    }
} finally { Pop-Location }
