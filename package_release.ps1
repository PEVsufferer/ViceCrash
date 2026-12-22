# SPDX-License-Identifier: GPL-3.0-or-later
# Bundles the Release build into dist/ViceCrash-v<version>-win64.zip
param(
    [string]$Version
)
$ErrorActionPreference = "Stop"
$root = $PSScriptRoot
if (-not $Version) {
    $cmake = Get-Content (Join-Path $root "CMakeLists.txt") -Raw
    if ($cmake -notmatch 'project\(ViceCrash VERSION ([0-9.]+)') { throw "No version in CMakeLists.txt" }
    $Version = "v" + $Matches[1]
}
# The license and notice files travel with the binaries, as their terms require.
$files = @(
    (Join-Path $root "build/bin/ViceCrash.asi"),
    (Join-Path $root "build/bin/ViceCrashUI.exe"),
    (Join-Path $root "ViceCrash.ini"),
    (Join-Path $root "LICENSE"),
    (Join-Path $root "THIRD_PARTY_NOTICES.md"),
    (Join-Path $root "README.md")
)
foreach ($f in $files) {
    if (-not (Test-Path $f)) { throw "Missing required file: $f (run the Release build first)" }
}

$dist = Join-Path $root "dist"
New-Item -ItemType Directory -Force $dist | Out-Null
$zip = Join-Path $dist "ViceCrash-$Version-win64.zip"
Compress-Archive -Path $files -DestinationPath $zip -Force

$sumsPath = Join-Path $dist "SHA256SUMS.txt"
@($zip, (Join-Path $root "LICENSE")) | ForEach-Object { "{0}  {1}" -f (Get-FileHash $_ -Algorithm SHA256).Hash.ToLower(), (Split-Path $_ -Leaf) } |
    Set-Content -Encoding ascii $sumsPath
Write-Host "Created $zip"
Get-Content $sumsPath | ForEach-Object { Write-Host $_ }
