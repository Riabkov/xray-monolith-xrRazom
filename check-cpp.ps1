<#
.SYNOPSIS
    Syntax + semantic check of xrRazom C++ translation units. Compiles nothing.

.DESCRIPTION
    Runs `cl /Zs` (MSVC parse-and-typecheck, no code generation, no output
    files) over the given .cpp files, or over the ones you have modified if you
    pass none. Flags mirror the Release|x64 block of
    src/xrGame/xrRazom/xrRazom.vcxproj plus src/Common.props.

    This is NOT a build and does not touch the deploy installs — build.ps1
    remains the only thing that produces a binary.

    clang-cl was evaluated for this and rejected: it cannot parse ~15
    MSVC-permissive constructs in the vanilla engine headers (FactoryPtr.h,
    a_star.h, luabind, ...), which would mean carrying a conformance diff
    against vanilla purely for tooling.

.EXAMPLE
    .\check-cpp.ps1
    Check every .cpp you have modified (staged, unstaged, or untracked).

.EXAMPLE
    .\check-cpp.ps1 src\xrGame\xrRazom\sync\xrr_rename_sync.cpp
#>
param([Parameter(ValueFromRemainingArguments)][string[]]$Files)

$ErrorActionPreference = 'Stop'
$Root = $PSScriptRoot
$Sln  = Join-Path $Root 'src'
$Sdk  = Join-Path $Root 'sdk'

if (-not $Files) {
    $Files = @(& git -C $Root status --porcelain --untracked-files=all) |
        ForEach-Object { ($_ -replace '^.{3}', '') -replace '^.+ -> ', '' } |
        Where-Object { $_ -like '*.cpp' }
    if (-not $Files) { Write-Host 'No modified .cpp files.' -ForegroundColor Yellow; exit 0 }
}

$Files = $Files | ForEach-Object {
    $p = if ([IO.Path]::IsPathRooted($_)) { $_ } else { Join-Path $Root $_ }
    if (-not (Test-Path $p)) { throw "No such file: $p" }
    (Resolve-Path $p).Path
}

# cl.exe needs the toolchain env; skip the ~2s batch call if it is already live.
# vswhere first: it is the only lookup that survives a non-default install path
# (VS does not have to live on C:) or a different edition. vswhere itself is
# always under Program Files (x86) even when the toolchain is not.
#
# -version pins the search to VS 2026, which is what /p:PlatformToolset=v145
# resolves to, so the checker parses with the compiler the build uses.
if (-not $env:VCToolsInstallDir) {
    $vcvars  = $null
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $vcvars = @(& $vswhere -latest -products '*' -version '[18.0,19.0)' `
                        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
                        -find 'VC\Auxiliary\Build\vcvars64.bat')[0]
    }
    if (-not $vcvars) {
        $vcvars = @(
            (Join-Path $env:ProgramFiles        'Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'),
            (Join-Path $env:ProgramFiles        'Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat'),
            (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat')
        ) | Where-Object { Test-Path $_ } | Select-Object -First 1
    }
    if (-not $vcvars) {
        throw "vcvars64.bat not found. Install VS 2026 or its Build Tools (workload VCTools + MSVC v145 + Windows11SDK.22621)."
    }
    cmd /c "call `"$vcvars`" >nul 2>&1 && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($matches[1])" $matches[2] -ErrorAction SilentlyContinue }
    }
}

# NEVER add /EHsc — xrCore.h hard-errors if _CPPUNWIND is set in a release config.
$clArgs = @('/nologo', '/Zs', '/std:c++17')
$clArgs += @(
    'WIN64', '_WIN64', '_VC80_UPGRADE=0x0710', '_SILENCE_STDEXT_HASH_DEPRECATION_WARNINGS',
    'STEAMNETWORKINGSOCKETS_STEAMAPI', 'STEAMNETWORKINGSOCKETS_STANDALONELIB', 'AL_LIBTYPE_STATIC',
    'XRGAME_EXPORTS', 'NDEBUG', 'WIN32', '_WINDOWS', '_SECURE_SCL=0'
) | ForEach-Object { "/D$_" }
$clArgs += @(
    (Join-Path $Root '3rd party\gns\include')
    (Join-Path $Sln 'xrGame')          # the vcxproj's ".."
    $Sln
    (Join-Path $Sln 'xrCore')
    (Join-Path $Sln 'xrServerEntities')
    (Join-Path $Sln 'xrNetServer')
    (Join-Path $Sln '3rd party\luajit-2\src')
    (Join-Path $Sln '3rd party\luabind')
    (Join-Path $Sln '3rd party\CxImage')
    (Join-Path $Sln '3rd party\OpenAL-new\include')
    (Join-Path $Sln '3rd party\opus\include')
    (Join-Path $Sln '3rd party\rnnoise\include')
    (Join-Path $Sln '3rd party')
    (Join-Path $Sln '3rd party\icu\include')
    (Join-Path $Sdk 'include')
    (Join-Path $Sdk 'include\OpenAutomate')
    (Join-Path $Sdk 'include\nvapi')
    (Join-Path $Sdk 'include\dxsdk')
) | ForEach-Object { "/I$_" }

Write-Host "Checking $($Files.Count) file(s) with cl /Zs ..." -ForegroundColor Cyan
$sw = [Diagnostics.Stopwatch]::StartNew()
$out = & cl $clArgs $Files 2>&1
$code = $LASTEXITCODE
$sw.Stop()

# Vanilla engine headers emit a constant background of warnings (C4311 in
# ispatial.h, ...) that no xrRazom edit can affect. Show warnings only for the
# files under test; show every error wherever it lands, since an edit CAN break
# an engine header it instantiates.
#
# "fatal error" is matched explicitly: cl writes C1083 (missing include) and the
# other C1xxx stops that way, and a pattern anchored on ": error " silently
# drops every one of them - which reads as "FAILED - 0 error(s)", the least
# useful thing this script can say.
$underTest = [Collections.Generic.HashSet[string]]::new([string[]]$Files, [StringComparer]::OrdinalIgnoreCase)
$diags = $out | Select-String -Pattern ': (fatal error|error|warning) [A-Z]+\d+' | Where-Object {
    $line = $_.Line
    $line -match ': (fatal )?error ' -or $line -match '\\xrGame\\xrRazom\\' -or
    ($line -match '^(.+?)\(\d+\)' -and $underTest.Contains($matches[1]))
}
$diags | ForEach-Object {
    $color = if ($_.Line -match ': (fatal )?error ') { 'Red' } else { 'Yellow' }
    Write-Host $_.Line -ForegroundColor $color
}

$errCount = ($diags | Where-Object { $_.Line -match ': (fatal )?error ' }).Count
if ($code -eq 0) {
    Write-Host ("OK - no errors ({0:n1}s)" -f $sw.Elapsed.TotalSeconds) -ForegroundColor Green
} else {
    Write-Host ("FAILED - $errCount error(s) ({0:n1}s)" -f $sw.Elapsed.TotalSeconds) -ForegroundColor Red
}
exit $code
