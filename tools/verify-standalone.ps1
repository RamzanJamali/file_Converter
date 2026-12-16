<#
.SYNOPSIS
    Verify that FileConverter.exe has no non-system / third-party DLL dependencies.

.DESCRIPTION
    Uses dumpbin.exe /dependents to list the DLLs the executable depends on
    and flags any that would break the "single static .exe" goal.

    Allowed system DLLs are informational only (not an allow-list enforced
    below; other DLLs that do not match a forbidden pattern are reported OK):
    KERNEL32, USER32, GDI32, COMDLG32, SHELL32, ole32, OLEAUT32, ADVAPI32,
    WS2_32, bcrypt, CRYPT32, shlwapi, imm32, winmm, dwmapi, uxtheme,
    propsys, ntdll, api-ms-win-*.

    Forbidden (case-insensitive): MSVC runtime DLLs (VCRUNTIME*, MSVCP*),
    wxWidgets DLLs, lib*.dll, python*, tesseract, leptonica, harfbuzz,
    pdfium, resvg, mupdf (kept as a guard even though MuPDF was removed
    in migration Phase 6 -- harmless if absent), zlib*, and
    ucrtbase.dll (not expected with /MT).

.PARAMETER Exe
    Path to the executable to check. Default: build\Release\FileConverter.exe

.EXITCODES
    0 - PASS: no forbidden DLL dependencies found.
    1 - FAIL: at least one forbidden DLL dependency found.
    2 - Executable not found.
    3 - dumpbin.exe not found.
#>
param(
    [string]$Exe = "build\Release\FileConverter.exe"
)

$ErrorActionPreference = "Continue"

$exePath = [System.IO.Path]::GetFullPath($Exe)

if (-not (Test-Path -LiteralPath $exePath)) {
    Write-Error "Executable not found: $exePath"
    exit 2
}

# --- Locate dumpbin.exe -------------------------------------------------
$dumpbin = $null

# (a) vswhere (preferred)
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path -LiteralPath $vswhere) {
    $found = & $vswhere -latest -products '*' -find "VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe" 2>$null |
        Select-Object -First 1
    if ($found -and (Test-Path -LiteralPath $found)) {
        $dumpbin = $found
    }
}

# (b) Fallback: dumpbin.exe on PATH
if (-not $dumpbin) {
    $cmd = Get-Command dumpbin.exe -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source) {
        $dumpbin = $cmd.Source
    }
}

# (c) Fallback: depth-limited recursive search under VS 2022 install root
# (manual depth count for Windows PowerShell 5.1 compatibility)
if (-not $dumpbin) {
    $vsRoot = "${env:ProgramFiles}\Microsoft Visual Studio\2022"
    if (Test-Path -LiteralPath $vsRoot) {
        $candidate = Get-ChildItem -LiteralPath $vsRoot -Recurse -Filter "dumpbin.exe" -ErrorAction SilentlyContinue |
            Where-Object {
                $_.FullName -match 'Hostx64\\x64\\dumpbin\.exe$' -and
                ([regex]::Matches($_.FullName.Substring($vsRoot.Length), '\\')).Count -le 10
            } |
            Select-Object -First 1
        if ($candidate) {
            $dumpbin = $candidate.FullName
        }
    }
}

if (-not $dumpbin) {
    Write-Error "dumpbin.exe not found. Install the Visual Studio 2022 Build Tools VCTools workload, or put dumpbin.exe on PATH, then re-run this script."
    exit 3
}

Write-Host "Executable: $exePath"
Write-Host "dumpbin:    $dumpbin"
Write-Host ""

# --- List dependents ----------------------------------------------------
$out = & $dumpbin /dependents $exePath 2>$null

$dlls = @(
    $out | ForEach-Object {
        if ($_ -match '^\s+(\S+\.dll)\s*$') {
            $Matches[1]
        }
    } | Sort-Object -Unique
)

$forbiddenPatterns = @(
    '^VCRUNTIME',
    '^MSVCP',
    '^wx.*\.dll$',
    '^lib.*\.dll$',
    '^python',
    'tesseract',
    'leptonica',
    'harfbuzz',
    'pdfium',
    'resvg',
    'mupdf',
    '^zlib',
    '^ucrtbase.*\.dll$'
)

$forbiddenFound = @()

foreach ($dll in $dlls) {
    $isForbidden = $false
    foreach ($pattern in $forbiddenPatterns) {
        if ($dll -match $pattern) {
            $isForbidden = $true
            break
        }
    }

    if ($isForbidden) {
        Write-Host "$dll -> FORBIDDEN"
        $forbiddenFound += $dll
    }
    else {
        Write-Host "$dll -> OK"
    }
}

Write-Host ""

if ($forbiddenFound.Count -gt 0) {
    $suffix = "ies"
    if ($forbiddenFound.Count -eq 1) {
        $suffix = "y"
    }
    Write-Host "FAIL: $($forbiddenFound.Count) forbidden DLL dependenc$suffix found:"
    foreach ($dll in $forbiddenFound) {
        Write-Host "  $dll"
    }
    exit 1
}

Write-Host "PASS: no non-system/third-party DLL dependencies found."
exit 0
