<#
.SYNOPSIS
    Build and deploy xrRazom into the GAMMA (MO2) test environment.

.DESCRIPTION
    Compile -> deploy to each GAMMA environment -> materialise the peer install.
    The steps live in lib\; this script is the sequence and the switches.

    GAMMA is not a vanilla install, which is why it has its own orchestrator:

    HOST is the real GAMMA - MO2 at $Mo2, game at $Game - and takes three
    different kinds of write:
      bin\      exes + networking runtime, which load outside the VFS.
      gamedata\ the modded-exes companion, LOOSE and merged (not mirrored): it
                must replace the older copies GAMMA ships in the same place, yet
                still lose to every MO2 mod - which is right, because GAMMA mods
                that deliberately override companion names keep winning.
      mods\     xrRazom's own gamedata as one MO2 mod at top priority, plus the
                optional add-ons as their own mods so users can toggle them.
    The modlist entry is re-registered every run: GAMMA's launcher resets it by
    design, and re-running this script is the repair.

    PEER is a flattened install launched WITHOUT MO2 - a second full GAMMA does
    not fit on disk, and one MO2 instance cannot drive two game processes. The
    flatten materialises the USVFS merge once, as NTFS hardlinks, so ~130 GB of
    mods costs only filesystem metadata. A stale flatten cannot silently desync a
    session: the HELLO config fingerprint hard-rejects a mismatched peer at join.

.PARAMETER Config
    Solution configuration to build. Default: DX11-AVX.

.PARAMETER All
    Build every standard configuration instead of one.

.PARAMETER SkipBuild
    Skip MSBuild and deploy whatever is already built.

.PARAMETER Force
    Drop xrGame/xrRazom object files and the exe's incremental link-time code
    generation state of the configurations being built before compiling, so the
    LTCG link regenerates code for every function. Other projects' objects are
    reused; Profiled and Verified have no LTCG.

.PARAMETER To
    GAMMA environments by name, from $XrrGammaEnvs in build.local.ps1. Omit to use
    every environment marked Default. See build.local.example.ps1.

.PARAMETER Mod
    Optional MO2 add-ons by key: ua, xrmpe, mas, devtools. Each is deployed as
    its own MO2 mod and forced enabled. Without the switch a previously deployed
    copy keeps whatever state the user set in MO2.
    NOTE: xrmpe is a GLOBAL animation and movement overhaul that changes the
    config fingerprint, so every session member needs the same state.

.PARAMETER SkipFlatten
    Keep the existing peer flatten and only overlay what this repo owns - the fast
    path for script iteration. Run a FULL flatten after changing the modlist,
    updating a GAMMA mod, editing the companion gamedata, or deleting one of our
    non-xrr_* overrides.

.PARAMETER SkipPeer
    Do not touch the peer install at all.

.PARAMETER SkipModlist
    Do not touch modlist.txt.

.PARAMETER Zip
    Also produce xrRazom-GAMMA-<Config>-<ZipLabel>.zip beside the repo: Anomaly\
    (bin + loose companion gamedata) + "GAMMA mods"\ + README.txt.

.PARAMETER ZipLabel
    Label for the zip name. Defaults to a timestamp.

.EXAMPLE
    .\build_gamma.ps1
    .\build_gamma.ps1 -SkipBuild
    .\build_gamma.ps1 -SkipBuild -SkipFlatten
    .\build_gamma.ps1 -SkipBuild -Mod ua
    .\build_gamma.ps1 -SkipBuild -SkipFlatten -To host,remote
    .\build_gamma.ps1 -Zip -ZipLabel v0.9

.NOTES
    Machine-specific settings live in build.local.ps1 (gitignored), shared with
    build.ps1 and release.ps1. See build.local.example.ps1.
#>
param(
    [string]   $Config = 'DX11-AVX',
    [switch]   $All,
    [switch]   $SkipBuild,
    [switch]   $Force,
    [string[]] $To = @(),
    [string[]] $Mod = @(),
    [switch]   $SkipFlatten,
    [switch]   $SkipPeer,
    [switch]   $SkipModlist,
    [switch]   $Zip,
    [string]   $ZipLabel = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. "$PSScriptRoot\lib\xrr-common.ps1"
. "$PSScriptRoot\lib\xrr-compile.ps1"
. "$PSScriptRoot\lib\xrr-gamma.ps1"

$xrr = Initialize-XrrBuild -Root $PSScriptRoot
$configs = @(if ($All) { $XrrAllConfigs } else { @($Config) })

# Everything that can be wrong about the request is checked before compiling.
foreach ($k in $Mod) {
    $m = Get-XrrMod -Key $k -Xrr $xrr
    if (-not $m.Mo2Name) { throw "'$k' is not offered for GAMMA - it ships its own equivalent." }
}
$envs = @(Resolve-XrrGammaEnvs -Xrr $xrr -Names $To)

if (-not $SkipPeer) {
    if (-not $xrr.GammaPeerRoot) { throw "No peer install configured. Set `$XrrGammaPeerRoot in $($xrr.LocalConfig), or pass -SkipPeer." }
    # Hardlinks cannot cross volumes, and the flatten is nothing but hardlinks.
    if ((Split-Path $envs[0].Mo2 -Qualifier) -ne (Split-Path $xrr.GammaPeerRoot -Qualifier)) {
        throw "Peer root must be on the same volume as $($envs[0].Mo2) (hardlinks)."
    }
}

# Only the local MO2 is detectable; a remote one open on the other machine would
# rewrite its modlist.txt on exit just the same, hence the warning.
if (-not $SkipModlist) {
    $mo2 = $null
    try { $mo2 = Get-Process -Name 'ModOrganizer' -ErrorAction Stop } catch {}
    if ($mo2) { throw 'ModOrganizer is running - it would overwrite modlist.txt on exit. Close it and re-run (or use -SkipModlist).' }
    if (@($envs | Where-Object { ([string]$_.Mo2).StartsWith('\\') }).Count) {
        Write-Host "`nNOTE: close ModOrganizer on the remote machine too - it cannot be detected from here." -ForegroundColor Yellow
    }
}

# ── Compile ──────────────────────────────────────────────────────────────────

if ($SkipBuild) {
    Write-Host 'Skipping MSBuild (-SkipBuild)' -ForegroundColor DarkYellow
} else {
    $null = Invoke-XrrCompile -Xrr $xrr -Configs $configs -Force:$Force
}

# ── Host deploy ──────────────────────────────────────────────────────────────

foreach ($env in $envs) {
    Write-Host "`nDeploying to GAMMA '$($env.Name)' ($($env.Game)) ..." -ForegroundColor Cyan
    Deploy-XrrGammaEnv -Xrr $xrr -Env $env -Configs $configs -Mo2Mods $Mod -SkipModlist:$SkipModlist
}

# ── Peer ─────────────────────────────────────────────────────────────────────
# Always driven from the first environment: the peer launches on this machine, so
# a remote MO2 has nothing to do with it.

if ($SkipPeer) {
    Write-Host "`nPeer install untouched (-SkipPeer)" -ForegroundColor DarkYellow
} elseif ($SkipFlatten) {
    Write-Host "`nPeer quick overlay (-SkipFlatten) ..." -ForegroundColor Cyan
    Update-XrrPeerOverlay -Xrr $xrr -Env $envs[0] -PeerRoot $xrr.GammaPeerRoot
} else {
    Write-Host "`nFlattening peer install -> $($xrr.GammaPeerRoot) ..." -ForegroundColor Cyan
    New-XrrPeerFlatten -Xrr $xrr -Env $envs[0] -PeerRoot $xrr.GammaPeerRoot
}

# ── Zip artifact ─────────────────────────────────────────────────────────────
# End-user layout: "Anomaly" merges into the game folder (mandatory for the exes;
# the companion gamedata rides along), "GAMMA mods" holds the MO2 entries.

if ($Zip) {
    $label  = if ($ZipLabel) { $ZipLabel } else { Get-Date -Format 'yyyyMMdd-HHmmss' }
    $zipOut = Join-Path (Split-Path $xrr.Root -Parent) "xrRazom-GAMMA-$(if ($All) { 'all' } else { $Config })-$label.zip"
    $stage  = Join-Path $xrr.Root '_build\_zip_gamma'
    $stgBin = Join-Path $stage 'Anomaly\bin'
    $stgGd  = Join-Path $stage 'Anomaly\gamedata'
    $stgMod = Join-Path $stage 'GAMMA mods'

    Write-Host "`nStaging GAMMA zip ..." -ForegroundColor Cyan
    if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
    New-Item -Path $stgBin -ItemType Directory -Force | Out-Null

    foreach ($cfg in $configs) {
        $src = Join-Path $xrr.BuildOut $XrrExeMap[$cfg]
        if (-not (Test-Path -LiteralPath $src)) { throw "$cfg was not built: $src" }
        Copy-Item $src (Join-Path $stgBin $XrrExeMap[$cfg]) -Force
    }
    foreach ($f in $XrrRuntimeFiles) {
        $src = Join-Path $xrr.XrrBinDir $f
        if (-not (Test-Path -LiteralPath $src)) { throw "Networking runtime missing from $($xrr.XrrBinDir): $f" }
        Copy-Item $src $stgBin -Force
    }
    Copy-XrrEngineRuntime -Xrr $xrr -DestDir $stgBin
    Copy-XrrLicenses -Xrr $xrr -DestDir $stgBin

    Copy-XrrRobocopy -Source $xrr.EngineGamedata -Dest $stgGd -What 'zip companion'
    Copy-XrrRobocopy -Source (Get-XrrFlatGamedata -Xrr $xrr) -Dest (Join-Path $stgMod "$XrrCoopModName\gamedata") -What 'zip co-op mod'
    foreach ($k in $Mod) {
        $m = Get-XrrMod -Key $k -Xrr $xrr
        Copy-XrrRobocopy -Source $m.Gamedata -Dest (Join-Path $stgMod "$($m.Mo2Name)\gamedata") -What "zip $($m.Mo2Name)"
        if ($m.Gamma) { Copy-XrrRobocopy -Source $m.Gamma -Dest (Join-Path $stgMod "$($m.Mo2Name)\gamedata") -What "zip $($m.Mo2Name) gamma overlay" }
    }

    [System.IO.File]::WriteAllText((Join-Path $stage 'README.txt'), @"
xrRazom co-op - GAMMA edition
=============================

Install (2 steps):

1. Open the "Anomaly" folder from this zip and copy its contents into your
   Anomaly game folder (the folder GAMMA's Mod Organizer 2 uses as game path,
   e.g. C:\Anomaly). Merge folders and overwrite files when asked. This
   installs the co-op executables and updates the engine's companion scripts
   to the version those executables need.

2. Copy the folder(s) inside "GAMMA mods" into your GAMMA "mods" folder
   (e.g. C:\GAMMA\mods). Then in Mod Organizer 2: press F5 to refresh, tick
   "$XrrCoopModName" to enable it, then right-click it -> Send to... ->
   Highest priority (so its files win).
   Optional add-ons, enable only if you want them:
     - "xrRazom UA Localization"  (Ukrainian text)
     - "xrRazom xrMPE Animations" (third-person animation overhaul; all
       players in a session must have the same state)

Play: launch the game through Mod Organizer 2 as usual. "Host" and "Join"
appear in the main menu.

Notes:
- After a GAMMA launcher "Install / Update" repeat both steps - the launcher
  restores the original executables and resets the mod list.
- Everyone in a session needs the same GAMMA mod setup: the game compares a
  config fingerprint on join and refuses mismatched installs.
"@)

    New-XrrZip -SourceDir $stage -ZipPath $zipOut
    Remove-Item $stage -Recurse -Force
    Write-Host "  -> $zipOut  ($([math]::Round((Get-Item $zipOut).Length / 1MB, 1)) MB)" -ForegroundColor Green
}

Write-Host "`nDone." -ForegroundColor Green
foreach ($env in $envs) {
    Write-Host "$($env.Name): launch GAMMA through MO2 (profile '$($xrr.GammaProfile)'). Gate: Host/Join in the main menu." -ForegroundColor Green
}
if (-not $SkipPeer) {
    Write-Host "peer: launch $($xrr.GammaPeerRoot)\bin\<exe> directly (no MO2)." -ForegroundColor Green
}
