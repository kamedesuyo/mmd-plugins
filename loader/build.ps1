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

    Write-Host "[build] Compiling x64\d3d9.dll ..."
    & $compiler -std=c++17 -O2 -Wall -Wextra -static -shared -s -I../include -Isrc src/loader.cpp -o x64/d3d9.dll -ldxguid -luuid -lcomctl32 -lshell32
    if ($LASTEXITCODE) { throw 'Failed to build x64\d3d9.dll' }
    Write-Host "[build] Built x64\d3d9.dll"

    if ($Test) {
        New-Item -ItemType Directory -Force 'D_work' | Out-Null
        Write-Host "[test] Compiling test plugin DLLs ..."
        & $compiler -std=c++17 -O2 -Wall -Wextra -static -shared -I../include -DTEST_ROLE_BACKEND tests/test_plugins.cpp -o D_work/mock_backend.dll
        if ($LASTEXITCODE) { throw 'mock_backend.dll build failed' }
        & $compiler -std=c++17 -O2 -Wall -Wextra -static -shared -I../include -DTEST_ROLE_OUTER tests/test_plugins.cpp -o D_work/plugin_outer.dll
        if ($LASTEXITCODE) { throw 'plugin_outer.dll build failed' }
        & $compiler -std=c++17 -O2 -Wall -Wextra -static -shared -I../include -DTEST_ROLE_INNER tests/test_plugins.cpp -o D_work/plugin_inner.dll
        if ($LASTEXITCODE) { throw 'plugin_inner.dll build failed' }
        & $compiler -std=c++17 -O2 -Wall -Wextra -static -shared -I../include -DTEST_ROLE_UTIL tests/test_plugins.cpp -o D_work/plugin_util.dll
        if ($LASTEXITCODE) { throw 'plugin_util.dll build failed' }

        Write-Host "[test] Compiling D_work\test_loader.exe ..."
        & $compiler -std=c++17 -O2 -Wall -Wextra -static -municode -I../include -Isrc tests/test_loader.cpp -o D_work/test_loader.exe
        if ($LASTEXITCODE) { throw 'test_loader.exe build failed' }

        Write-Host "[test] Running D_work\test_loader.exe ..."
        & .\D_work\test_loader.exe
        if ($LASTEXITCODE) { throw "Loader tests failed (exit=$LASTEXITCODE)" }
    }
} finally {
    Pop-Location
}
