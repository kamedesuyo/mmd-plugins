param(
    [switch]$Test,
    [switch]$Package,
    [string]$Version = "1.0.0",
    [string]$Target = "all"
)
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    $allTargets = @("loader", "turbo", "frame-drop", "animeblur", "mediapipe", "guard", "exKeyframe", "exCamera")
    $selected = if ($Target -eq "all") { $allTargets } else { @($Target) }

    foreach ($t in $selected) {
        $dir = if ($t -eq "loader") { "loader" } else { "plugins\$t" }
        if (-not (Test-Path "$dir\build.ps1")) {
            throw "Unknown target: $t ($dir\build.ps1 not found)"
        }
        Write-Host "`n========== [$t] ==========" -ForegroundColor Cyan
        if ($Test -and $t -ne "frame-drop") {
            & ".\$dir\build.ps1" -Test
        } else {
            & ".\$dir\build.ps1"
        }
        if ($LASTEXITCODE) { throw "Build/test failed for target: $t" }
    }

    if ($Package) {
        $stage = "dist\mmd-plugins-v$Version"
        if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
        New-Item -ItemType Directory -Force "$stage\x64\plugins" | Out-Null

        Copy-Item -Force "loader\x64\d3d9.dll"                 "$stage\x64\d3d9.dll"
        Copy-Item -Force "loader\config\MMD_Plugins.ini"       "$stage\MMD_Plugins.ini"
        Copy-Item -Force "plugins\turbo\x64\d3d9.dll"          "$stage\x64\plugins\mmd-turbo.dll"
        Copy-Item -Force "plugins\turbo\config\MMD_Turbo.ini"  "$stage\MMD_Turbo.ini"
        Copy-Item -Force "plugins\frame-drop\x64\d3d9.dll"     "$stage\x64\plugins\mmd-frame-drop.dll"
        Copy-Item -Force "plugins\animeblur\x64\plugins\mmd-animeblur.dll" "$stage\x64\plugins\mmd-animeblur.dll"
        Copy-Item -Force "plugins\mediapipe\x64\mmd-mediapipe.dll"         "$stage\x64\plugins\mmd-mediapipe.dll"
        Copy-Item -Force "plugins\mediapipe\config\MMD_MediaPipe.ini"      "$stage\x64\plugins\MMD_MediaPipe.ini"
        Copy-Item -Force "plugins\guard\x64\mmd-guard.dll"                 "$stage\x64\plugins\mmd-guard.dll"
        Copy-Item -Force "plugins\guard\config\MMD_Guard.ini"              "$stage\x64\plugins\MMD_Guard.ini"
        Copy-Item -Force "plugins\exKeyframe\x64\mmd-exKeyframe.dll"       "$stage\x64\plugins\mmd-exKeyframe.dll"
        Copy-Item -Force "plugins\exKeyframe\config\MMD_ExKeyframe.ini"    "$stage\x64\plugins\MMD_ExKeyframe.ini"
        Copy-Item -Force "plugins\exCamera\x64\mmd-exCamera.dll"           "$stage\x64\plugins\mmd-exCamera.dll"
        Copy-Item -Force "plugins\exCamera\config\MMD_ExCamera.ini"        "$stage\x64\plugins\MMD_ExCamera.ini"
        Copy-Item -Force "README.md" "$stage\README.txt"
        Copy-Item -Force "LICENSE"   "$stage\LICENSE.txt"

        $zipPath = "dist\mmd-plugins-v$Version.zip"
        if (Test-Path $zipPath) { Remove-Item -Force $zipPath }
        Compress-Archive -Path "$stage\*" -DestinationPath $zipPath -CompressionLevel Optimal
        Write-Host "`n[package] Created $zipPath ($((Get-Item $zipPath).Length) bytes)" -ForegroundColor Green
    }
} finally {
    Pop-Location
}