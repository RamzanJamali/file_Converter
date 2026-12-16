<#
.SYNOPSIS
    Build the distributable release zip for FileConverter.

.DESCRIPTION
    Usage:
        powershell -ExecutionPolicy Bypass -File tools\make-release.ps1 [-Version 1.0.0] [-ExePath build\Release\FileConverter.exe]

    Creates dist\FileConverter-<Version>-win64.zip (dist/ is
    git-ignored) containing exactly, flat with no folders:
        FileConverter.exe, LICENSE, LICENSES, NOTICE, README.md

    Rationale: binary redistribution must carry the license texts
    with the executable. LICENSES collects every third-party
    component's license (see tools/make-licenses.ps1); NOTICE is
    the Apache-2.0 notice; LICENSE is this project's license.

    GitHub Release steps:
        1. Tag the release (e.g. v1.0.0) and create a GitHub
           Release from the tag.
        2. Attach dist\FileConverter-<Version>-win64.zip as a
           release asset.
        3. Users download, unzip anywhere, and run
           FileConverter.exe (no installer; settings are written
           next to the exe as FileConverter.ini).

    Fails loudly (throws) if any required input is missing.
#>
param(
    [string]$Version = "1.0.0",
    [string]$ExePath = "build\Release\FileConverter.exe"
)

$ErrorActionPreference = "Stop"

$root = Split-Path $PSScriptRoot -Parent
$exeFull = Join-Path $root $ExePath
$required = @(
    @{ Label = "executable"; Path = $exeFull }
    @{ Label = "LICENSE";    Path = (Join-Path $root "LICENSE") }
    @{ Label = "LICENSES";   Path = (Join-Path $root "LICENSES") }
    @{ Label = "NOTICE";     Path = (Join-Path $root "NOTICE") }
    @{ Label = "README.md";  Path = (Join-Path $root "README.md") }
)
foreach ($r in $required) {
    if (-not (Test-Path -LiteralPath $r.Path)) {
        throw "make-release: required input missing ($($r.Label)): $($r.Path)"
    }
}

$dist = Join-Path $root "dist"
New-Item -ItemType Directory -Force -Path $dist | Out-Null
$zipPath = Join-Path $dist ("FileConverter-{0}-win64.zip" -f $Version)
if (Test-Path -LiteralPath $zipPath) {
    Remove-Item -LiteralPath $zipPath -Force
}

$stage = Join-Path $env:TEMP ("fc-release-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $stage | Out-Null
try {
    Copy-Item -LiteralPath $exeFull -Destination (Join-Path $stage "FileConverter.exe")
    foreach ($name in @("LICENSE", "LICENSES", "NOTICE", "README.md")) {
        Copy-Item -LiteralPath (Join-Path $root $name) -Destination (Join-Path $stage $name)
    }
    Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zipPath -CompressionLevel Optimal
} finally {
    Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
}

Add-Type -AssemblyName System.IO.Compression.FileSystem
$zip = [System.IO.Compression.ZipFile]::OpenRead($zipPath)
try {
    Write-Host "Wrote $zipPath ($((Get-Item -LiteralPath $zipPath).Length) bytes)"
    Write-Host "Entries:"
    foreach ($entry in $zip.Entries) {
        Write-Host ("  {0}  {1}" -f $entry.FullName, $entry.Length)
    }
} finally {
    $zip.Dispose()
}
