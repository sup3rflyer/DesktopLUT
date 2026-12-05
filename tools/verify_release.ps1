<#
.SYNOPSIS
    Verifies Release x64 PE security mitigations, embedded manifest, VERSIONINFO,
    and PDB path hygiene for DesktopLUT.exe and DwmHook.dll.
#>
param(
    [string]$BinDir = (Join-Path $PSScriptRoot "..\bin\Release"),
    [string]$VersionHeader = (Join-Path $PSScriptRoot "..\src\version.h")
)

$ErrorActionPreference = "Stop"

function Find-Tool([string]$Name) {
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $roots = @(
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Tools\MSVC",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Tools\MSVC",
        "C:\Program Files (x86)\Windows Kits\10\bin"
    )
    foreach ($r in $roots) {
        if (Test-Path $r) {
            $hit = Get-ChildItem -Path $r -Recurse -Filter $Name -ErrorAction SilentlyContinue |
                   Where-Object { $_.FullName -match 'Hostx64\\x64|x64\\' } |
                   Sort-Object FullName -Descending | Select-Object -First 1
            if ($hit) { return $hit.FullName }
        }
    }
    throw "Could not locate $Name"
}

$dumpbin = Find-Tool "dumpbin.exe"
$mt = Find-Tool "mt.exe"

$exe = Join-Path $BinDir "DesktopLUT.exe"
$dll = Join-Path $BinDir "DwmHook.dll"
foreach ($f in @($exe, $dll)) {
    if (-not (Test-Path $f)) { throw "Missing binary: $f" }
}

$verText = Get-Content -Raw $VersionHeader
if ($verText -notmatch '#define\s+DESKTOPLUT_VERSION_STR\s+"([^"]+)"') {
    throw "Could not parse DESKTOPLUT_VERSION_STR from $VersionHeader"
}
$expectedVersion = $Matches[1]

$failures = [System.Collections.Generic.List[string]]::new()
function Assert-Check([bool]$Cond, [string]$Desc) {
    if ($Cond) {
        Write-Host "  [PASS] $Desc" -ForegroundColor Green
    } else {
        Write-Host "  [FAIL] $Desc" -ForegroundColor Red
        $failures.Add($Desc)
    }
}

function Check-Binary([string]$Path, [bool]$IsExe) {
    $name = Split-Path -Leaf $Path
    Write-Host "`nChecking $name ($Path):"
    $hdr = (& $dumpbin /headers /loadconfig $Path 2>&1) -join "`n"
    $dep = (& $dumpbin /dependents $Path 2>&1) -join "`n"

    Assert-Check ($hdr -match 'High Entropy Virtual Addresses') "$name has /HIGHENTROPYVA"
    Assert-Check ($hdr -match 'Dynamic base') "$name has /DYNAMICBASE"
    Assert-Check ($hdr -match 'NX compatible') "$name has /NXCOMPAT"
    Assert-Check ($hdr -match 'Guard') "$name has /guard:cf (GUARD_CF characteristic)"
    Assert-Check ($hdr -match 'CET compatible') "$name has /CETCOMPAT"
    Assert-Check ($hdr -match 'Guard CF function table' -and ($hdr -notmatch 'Guard CF function count\s+0\b')) "$name has non-empty Guard CF function table"

    # Ensure no absolute drive-letter local path leaked into RSDS PDB entry
    $rsdsLine = ($hdr -split "`n" | Where-Object { $_ -match 'Format: RSDS' } | Select-Object -First 1)
    Assert-Check ($rsdsLine -and ($rsdsLine -notmatch '[A-Za-z]:\\')) "$name PDB path has no local drive path ($rsdsLine)"

    # VERSIONINFO matches src/version.h
    $vi = (Get-Item $Path).VersionInfo
    Assert-Check ($vi.FileVersion -eq $expectedVersion) "$name FileVersion == $expectedVersion (got '$($vi.FileVersion)')"
    Assert-Check ($vi.ProductVersion -eq $expectedVersion) "$name ProductVersion == $expectedVersion (got '$($vi.ProductVersion)')"

    if ($IsExe) {
        Assert-Check ($hdr -match '(0800\s+Dependent Load Flag|Dependent Load Flag\s+0800\b)') "$name has /DEPENDENTLOADFLAG:0x800"
        $ilk = [System.IO.Path]::ChangeExtension($Path, ".ilk")
        Assert-Check (-not (Test-Path $ilk)) "$name has no incremental .ilk file"

        $tmpMan = Join-Path $env:TEMP ("dlut_manifest_" + [guid]::NewGuid().ToString("N") + ".xml")
        try {
            & $mt -nologo -inputresource:"$Path;#1" -out:$tmpMan | Out-Null
            $man = Get-Content -Raw $tmpMan
            Assert-Check ($man -match 'requireAdministrator') "$name manifest has requireAdministrator"
            Assert-Check ($man -match '8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a') "$name manifest has Win10/11 supportedOS GUID"
            Assert-Check ($man -match 'PerMonitorV2') "$name manifest has PerMonitorV2 DPI awareness"
            Assert-Check ($man -match 'longPathAware[^>]*>true<') "$name manifest has longPathAware=true"
        } finally {
            Remove-Item $tmpMan -ErrorAction SilentlyContinue
        }
    } else {
        Assert-Check ($dep -notmatch 'd3dcompiler') "$name does not import d3dcompiler"
    }
}

Check-Binary $exe $true
Check-Binary $dll $false

if ($failures.Count -gt 0) {
    Write-Host "`nRelease verification FAILED ($($failures.Count) issue(s)):" -ForegroundColor Red
    $failures | ForEach-Object { Write-Host " - $_" -ForegroundColor Red }
    exit 1
}

Write-Host "`nAll release verification checks PASSED." -ForegroundColor Green
exit 0
