<#
.SYNOPSIS
    Assemble the public xrRazom release: the Slim and/or Full-Bundle zip.

.DESCRIPTION
    Orchestrator only: gate the version, pack, compile, stage, zip. Every step
    lives in lib\ and is shared with build.ps1, so a bundle and a test install
    are built from the same code and carry the same tree:
      Anomaly\bin\       exes + networking runtime
      Anomaly\gamedata\  the modded-exes companion (repo-root gamedata\), loose
      gamedata\          xrRazom's gamedata over the required xrMPE animations
      options\<name>\    Full-Bundle only: one optional mod each
      fomod\             the Mod Organizer 2 installer for the above
    Anomaly\ merges into the game folder; gamedata\ installs like any mod, and so
    does whichever options\<name>\ the player wants.

    The compile always recompiles xrGame and xrRazom and drops the exe's
    incremental link state (for the configurations being built), so the LTCG
    link regenerates code for every function. Other projects' objects are
    reused.

    Bundle composition comes from the mod table in lib\xrr-common.ps1 - a mod's
    Bundle field decides which zips carry it. Both bundles are the same build:
    identical binaries and co-op gamedata, differing only in which optional mods
    ride along. xrMPE is tagged Slim because its animations are what players see
    on each other; MCM, FDDA and the UA translation are conveniences and ship as
    options in Full only.

.PARAMETER Version
    Release version, matching XRR_MOD_VERSION in xrr_net_handshake.cpp. The
    checkout is checked against it, so a release cannot be cut from a tree that
    was never version-bumped.

.PARAMETER Tag
    Pre-release build tag appended to the version, such as -rc.2 or
    -dev.8133ad8f2c. It is compiled into the exes, so only builds with the same tag
    can play together, and it lands in the zip names. Empty for a release, which
    then refuses a tree with uncommitted changes.

.PARAMETER Bundle
    Which bundles to produce: All (default), Slim or Full.

.PARAMETER Config
    Compile only this configuration instead of all eight. A test seam: the zips
    are real but carry one exe, so they are marked partial in the manifest and the
    config lands in the file name.

.PARAMETER SkipBuild
    Do not compile; use whatever is already in _build\_game\bin_dbg. An exe
    older than HEAD's commit is staged anyway, with a warning.

.PARAMETER Force
    Repack every archive regardless of the cache. Does not affect the compile,
    which always recompiles xrGame/xrRazom and drops the incremental link state.

.PARAMETER OutDir
    Where the zips land. Default: _build\_release_out\.

.EXAMPLE
    .\release.ps1 -Version 1.4
    .\release.ps1 -Version 1.4 -Bundle Full
    .\release.ps1 -Version 1.5 -Tag '-rc.1' -Bundle Slim
    .\release.ps1 -Version 1.4 -Config DX11-AVX      # fast end-to-end test

.NOTES
    Nothing here fetches, pulls or merges. A release is cut from the commit this
    checkout is already on.
#>
param(
    [Parameter(Mandatory = $true)][string] $Version,
    [string] $Tag = '',
    [ValidateSet('All', 'Slim', 'Full')][string] $Bundle = 'All',
    [string] $Config = '',
    [switch] $SkipBuild,
    [switch] $Force,
    [string] $OutDir = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. "$PSScriptRoot\lib\xrr-common.ps1"
. "$PSScriptRoot\lib\xrr-compile.ps1"
. "$PSScriptRoot\lib\xrr-pack.ps1"
. "$PSScriptRoot\lib\xrr-stage.ps1"
. "$PSScriptRoot\lib\xrr-fomod.ps1"

$xrr = Initialize-XrrBuild -Root $PSScriptRoot
if (-not $OutDir) { $OutDir = Join-Path $xrr.Root '_build\_release_out' }

# @() around the whole if: its output goes through the pipeline, which unrolls a
# single-element array back to a scalar - and a scalar has no .Count.
$configs = @(if ($Config) { @($Config) } else { $XrrAllConfigs })

# ── Identity ─────────────────────────────────────────────────────────────────

$handshakeCpp = Join-Path $xrr.Root 'src\xrGame\xrRazom\net\xrr_net_handshake.cpp'
$text = Get-Content -Raw -LiteralPath $handshakeCpp

$m = [regex]::Match($text, 'XRR_MOD_VERSION\s*=\s*"([^"]+)"')
if (-not $m.Success) { throw "Cannot read XRR_MOD_VERSION from $handshakeCpp" }
$modVersion = $m.Groups[1].Value
$m = [regex]::Match($text, 'XRR_PROTOCOL_VERSION\s*=\s*(\d+)')
if (-not $m.Success) { throw "Cannot read XRR_PROTOCOL_VERSION from $handshakeCpp" }
$protocol = [int]$m.Groups[1].Value

$commit = (& git -C $xrr.Root rev-parse --short HEAD)
if ($LASTEXITCODE -ne 0) { throw "Not a git checkout: $($xrr.Root)" }
$branch = (& git -C $xrr.Root rev-parse --abbrev-ref HEAD)
$dirty  = [bool](& git -C $xrr.Root status --porcelain)
$engine = "$branch @ $commit$(if ($dirty) { ' (dirty)' })"

$fullVersion = "$Version$Tag"
Write-Host "Bundle $Bundle, version $fullVersion" -ForegroundColor Cyan
if ($Config) { Write-Host "  PARTIAL BUILD: $Config only - test artifact, not a release." -ForegroundColor Yellow }
Write-Host "  $engine  mod v$modVersion, protocol $protocol" -ForegroundColor Cyan
if ($modVersion -ne $Version) {
    throw "The checkout is at XRR_MOD_VERSION $modVersion, not $Version. Bump it in $handshakeCpp, or pass the version it really is."
}
if ($dirty) {
    if (-not $Tag) { throw "Uncommitted changes: an untagged build would join $Version players with other code. Commit, or pass a -Tag such as '-test.1'." }
    Write-Host "      WARNING: uncommitted changes - not reproducible from $commit." -ForegroundColor Yellow
}

# ── Pack, then compile ───────────────────────────────────────────────────────
# Packing goes first: it is cached and usually instant, and a missing mod source
# should not cost a compile before it is reported.

Write-Host "`nArchives ..." -ForegroundColor Cyan
$mods = @(Get-XrrReleaseMods -Xrr $xrr -Tier $(if ($Bundle -eq 'Slim') { 'Slim' } else { 'Full' }) -Force:$Force)

if ($SkipBuild) {
    Write-Host "`nSkipping MSBuild (-SkipBuild)" -ForegroundColor DarkYellow
    $headTime = [DateTimeOffset]::FromUnixTimeSeconds([long](& git -C $xrr.Root log -1 --format=%ct)).UtcDateTime
    foreach ($exe in ($configs | ForEach-Object { $XrrExeMap[$_] } | Select-Object -Unique)) {
        $path = Join-Path $xrr.BuildOut $exe
        if (-not (Test-Path -LiteralPath $path)) { continue }
        if ((Get-Item -LiteralPath $path).LastWriteTimeUtc -lt $headTime) {
            Write-Host "  WARNING: $exe is older than the HEAD commit ($commit) and will be staged as built from it." -ForegroundColor Yellow
        }
        # Latin-1 maps bytes 1:1. No printable byte before it, or "1.5" would match "_XRAY_1.5".
        $bytes = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($path))
        if (-not [regex]::IsMatch($bytes, '(?<![\x20-\x7E])' + [regex]::Escape($fullVersion) + '\x00')) {
            throw "$exe was not built as version $fullVersion; rebuild it with build tag '$Tag'."
        }
    }
} else {
    $null = Invoke-XrrCompile -Xrr $xrr -Configs $configs -BuildTag $Tag -Force
}

# ── Assemble ─────────────────────────────────────────────────────────────────

$mcm  = Join-Path $xrr.ThirdPartyMods "$XrrMcmDir\gamedata"
$work = Join-Path $xrr.Root '_build\_release_work'
if (Test-Path $work) { Remove-Item $work -Recurse -Force }
if (-not (Test-Path $OutDir)) { New-Item -Path $OutDir -ItemType Directory -Force | Out-Null }

function New-Bundle([string]$name, [string]$tier) {
    Write-Host "`n=== $name ===" -ForegroundColor Cyan

    # The root is the Slim tree in both bundles: loose mods merge under
    # xrRazom's gamedata, packed ones go to db\mods. Full adds MCM and its own
    # mods as options, one folder each, for the installer to offer.
    $slim    = @($mods | Where-Object { $_.Bundle -eq 'Slim' })
    $loose   = @($slim | Where-Object { -not $_.Path } | ForEach-Object { $_.Gamedata })
    $db0     = @($slim | Where-Object { $_.Path } | ForEach-Object { $_.Path })
    $gamma   = @($slim | Where-Object { $_.Gamma } | ForEach-Object { $_.Gamma })
    # The installer keys a gamma overlay on the GAMMA answer alone, not on an option's box.
    $optGamma = @($mods | Where-Object { $_.Bundle -ne 'Slim' -and $_.Gamma })
    if ($optGamma.Count) { throw "A gamma overlay is supported only on Slim mods: $(($optGamma | ForEach-Object { $_.Key }) -join ', ')" }
    $options = @()
    if ($tier -eq 'Full') {
        $options += [pscustomobject]@{ Name = $XrrMcmDir; NoGamma = $true; Gamedata = $mcm; Db0 = '' }
        foreach ($m in @($mods | Where-Object { $_.Bundle -eq 'Full' })) {
            $options += [pscustomobject]@{ Name = $m.Dir; NoGamma = $m.NoGamma; Db0 = $m.Path
                                           Gamedata = $(if ($m.Path) { '' } else { $m.Gamedata }) }
        }
    }

    $dest = New-XrrStage -Xrr $xrr -Dest (Join-Path $work $name) -Configs $configs `
                         -GamedataDirs ($loose + (Get-XrrFlatGamedata -Xrr $xrr)) -Db0Paths $db0 -Options $options -GammaDirs $gamma
    New-XrrFomod -Stage $dest -Version $fullVersion -Options $options

    $included = ($slim | ForEach-Object { $_.Key }) -join ', '
    if ($options.Count) { $included += "; options: $(($options | ForEach-Object { $_.Name }) -join ', ')" }
    if ($gamma.Count)   { $included += "; GAMMA-only: $(($slim | Where-Object { $_.Gamma } | ForEach-Object { $_.Key }) -join ', ')" }
    Write-Host "  $included" -ForegroundColor Gray

    # Describe the bundle, not the request: a reused build tree can hold fewer
    # exes than the flags imply, and it is the tree that ships.
    # @() because a single-element array unrolls to a scalar on return, and a
    # scalar has no .Count under StrictMode.
    $staged = @(Get-XrrStagedConfigs -Stage $dest)
    Set-Content -LiteralPath (Join-Path $dest 'xrRazom-release.txt') -Encoding utf8 -Value @(
        "xrRazom $fullVersion - $name",
        '',
        "protocol      $protocol",
        "engine        $engine",
        "configs       $(if ($staged.Count -eq $XrrAllConfigs.Count) { "all $($staged.Count)" } else { "PARTIAL - $($staged -join ', ')" })",
        "included      $included")

    # A partial cut says so in the name, so a test zip can never be mistaken for
    # a release one.
    $suffix = if ($Config) { "-$Config" } else { '' }
    $zip = Join-Path $OutDir "xrRazom-$fullVersion-$name$suffix.zip"
    New-XrrZip -SourceDir $dest -ZipPath $zip
    Write-Host "  -> $zip  ($([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)" -ForegroundColor Green
}

if ($Bundle -ne 'Full') { New-Bundle 'Slim'        'Slim' }
if ($Bundle -ne 'Slim') { New-Bundle 'Full-Bundle' 'Full' }

Remove-Item $work -Recurse -Force
Write-Host "`nDone. Artifacts in $OutDir" -ForegroundColor Green
