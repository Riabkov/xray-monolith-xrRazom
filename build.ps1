<#
.SYNOPSIS
    Build xrRazom and deploy it to local test installs.

.DESCRIPTION
    Compile -> pack -> stage -> deploy. Each step lives in lib\, so this script
    is the sequence and the switches, nothing else.

    The staged tree is the single deployable - installs receive exactly what
    -Zip contains:
      Anomaly\bin\       exes + networking runtime
      Anomaly\gamedata\  the modded-exes companion (repo-root gamedata\), loose
      gamedata\          xrRazom's gamedata (+ MCM, + xrMPE under -Mod xrmpe)
      db\mods\           packed -Mod archives, only when any are requested
    Anomaly\ merges into the game folder; gamedata\ and db\ install like any mod.
    A deploy lays both gamedata halves into the install's gamedata\, companion
    first, and removes the archives older builds packed and that are loose now.

    Every -Mod but xrmpe is packed. The archives are cached in $Db0Cache and reused
    until their sources change. xrMPE is never packed: an archive loses to every
    loose file, so under MO2 any other mod would override its animations.

.PARAMETER Config
    Solution configuration to build. Default: DX11-AVX.
    DX8/DX9/DX10/DX11 (+ -AVX), Release, Release-AVX, VerifiedDX11, ProfiledDX11.

.PARAMETER All
    Build every standard configuration instead of one. The eight cost roughly two
    real compiles - they share project configurations and differ only in the
    renderer project - not eight.

.PARAMETER Compile
    Compile and stop: no packing, staging, deploying or zipping.

.PARAMETER SkipBuild
    Skip MSBuild and use whatever is already in _build\_game\bin_dbg. Use it for
    script-only changes: the exe carries the commit in its version, so a compile
    after any new commit relinks it.

.PARAMETER Mod
    Third-party mods to include, by key: fdda, ua, xrmpe, plus the test-only mas
    and devtools (the Lua profiler). All but xrmpe are packed into their db\mods
    archives; xrmpe is staged loose into gamedata\. Either way the mod stays in
    an install until removed by hand. Off by default.

.PARAMETER MCM
    Also stage the third-party Mod Configuration Menu loose into gamedata\.
    NOTE: MCM ships its own ui_main_menu.script, and that is the copy xrRazom's
    main-menu patch attaches to when present; without it the patch attaches to
    the base game's. Both are supported - this switch chooses which one a test
    run exercises. Omitting it prunes MCM back out of the installs.

.PARAMETER SkipPack
    Do not run xrCompress at all; reuse whatever the cache already holds. Fails
    if something needed was never packed.

.PARAMETER Force
    Drop xrGame/xrRazom object files and the exe's incremental link-time code
    generation state of the configurations being built before compiling, so the
    LTCG link regenerates code for every function (other projects' objects are
    reused; Profiled and Verified have no LTCG), and repack every -Mod archive
    regardless of the cache.

.PARAMETER To
    Deploy targets by name, from $XrrDeployTargets in build.local.ps1. Omit to
    use every target marked Default. See build.local.example.ps1.

.PARAMETER NoDeploy
    Do not touch any install.

.PARAMETER SkipRuntime
    Leave the networking DLLs alone when deploying. They are the files a running
    game holds open.

.PARAMETER Stage
    Write the staged tree to this path instead of deploying. Implies -NoDeploy.

.PARAMETER Zip
    Also zip the staged tree (layout above) to xrRazom-<Config>-<ZipLabel>.zip
    beside the repo, with the release's MO2 installer (fomod\, no add-on pages).
    It names the mod xrRazom Co-op, so MO2 installs over the previous copy
    instead of beside it.

.PARAMETER ZipLabel
    Label for the zip name. Defaults to the short HEAD hash.

.EXAMPLE
    .\build.ps1
    .\build.ps1 -SkipBuild
    .\build.ps1 -All -Mod fdda,ua,xrmpe -MCM
    .\build.ps1 -To remote
    .\build.ps1 -Compile -Config DX11-AVX
    .\build.ps1 -Stage D:\tmp\stage -All

.NOTES
    Machine-specific settings live in build.local.ps1 (gitignored). Nothing in it
    is required unless you deploy: see build.local.example.ps1.
#>
param(
    [string]   $Config = 'DX11-AVX',
    [switch]   $All,
    [switch]   $Compile,
    [switch]   $SkipBuild,
    [string[]] $Mod = @(),
    [switch]   $MCM,
    [switch]   $SkipPack,
    [switch]   $Force,
    [string[]] $To = @(),
    [switch]   $NoDeploy,
    [switch]   $SkipRuntime,
    [string]   $Stage = '',
    [switch]   $Zip,
    [string]   $ZipLabel = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

. "$PSScriptRoot\lib\xrr-common.ps1"
. "$PSScriptRoot\lib\xrr-compile.ps1"
. "$PSScriptRoot\lib\xrr-pack.ps1"
. "$PSScriptRoot\lib\xrr-stage.ps1"
. "$PSScriptRoot\lib\xrr-fomod.ps1"

$xrr = Initialize-XrrBuild -Root $PSScriptRoot

# @() around the whole if: its output goes through the pipeline, which unrolls a
# single-element array back to a scalar.
$configs = @(if ($All) { $XrrAllConfigs } else { @($Config) })

# Everything that can be wrong about the request is checked here, before any
# compiling or packing: a typo should not cost a build first.
foreach ($k in $Mod) { $null = Get-XrrMod -Key $k -Xrr $xrr }
$deployTo = @()
if (-not ($Stage -or $NoDeploy)) {
    . "$PSScriptRoot\lib\xrr-deploy.ps1"
    $deployTo = @(Resolve-XrrDeployTargets -Xrr $xrr -Names $To)
}

# ── Compile ──────────────────────────────────────────────────────────────────

if ($SkipBuild) {
    Write-Host "Skipping MSBuild (-SkipBuild)" -ForegroundColor DarkYellow
} else {
    $null = Invoke-XrrCompile -Xrr $xrr -Configs $configs -Force:$Force
}
if ($Compile) { Write-Host "`nCompiled." -ForegroundColor Green; return }

# ── Pack ─────────────────────────────────────────────────────────────────────

Write-Host "`nArchives ..." -ForegroundColor Cyan
$mods   = @($Mod | ForEach-Object { Get-XrrMod -Key $_ -Xrr $xrr })
$packed = @($mods | Where-Object { $_.Db })
$db0 = @()
if (-not $packed.Count) {
    Write-Host '  none requested' -ForegroundColor DarkGray
} elseif ($SkipPack) {
    # Named archives must still exist, or the stage would ship silently short.
    foreach ($m in $packed) {
        $p = Join-Path $xrr.Db0Cache $m.Db
        if (-not (Test-Path -LiteralPath $p)) { throw "-SkipPack, but $($m.Db) was never packed: $p" }
        $db0 += $p
    }
    Write-Host "  reusing $($db0.Count) cached archive(s) (-SkipPack)" -ForegroundColor DarkYellow
} else {
    foreach ($m in $packed) {
        $db0 += Get-XrrDb0 -Xrr $xrr -Source $m.Gamedata -Name $m.Db -Label $m.Key -Force:$Force
    }
}

# ── Stage ────────────────────────────────────────────────────────────────────

# Loose mods go under xrRazom's gamedata, so its files win a name clash.
$gamedataDirs = @($mods | Where-Object { -not $_.Db } | ForEach-Object { $_.Gamedata }) + (Get-XrrFlatGamedata -Xrr $xrr)
if ($MCM) {
    $mcmPath = Join-Path $xrr.ThirdPartyMods "$XrrMcmDir\gamedata"
    if (-not (Test-Path $mcmPath)) { throw "MCM requested but not found: $mcmPath" }
    $gamedataDirs += $mcmPath
}

$stagePath = if ($Stage) { $Stage } else { Join-Path $xrr.Root '_build\_stage' }
Write-Host "`nStaging -> $stagePath" -ForegroundColor Cyan
$gammaDirs = @($mods | Where-Object { $_.Gamma } | ForEach-Object { $_.Gamma })
$options = @()
if ($Zip) {
    $grass = Get-XrrMod -Key 'grass' -Xrr $xrr
    $options += [pscustomobject]@{ Name = $grass.Dir; NoGamma = $false; GammaOnly = $true; Gamedata = $grass.Gamedata; Db0 = '' }
}
$null = New-XrrStage -Xrr $xrr -Dest $stagePath -Configs $configs -GamedataDirs $gamedataDirs -Db0Paths $db0 -Options $options -GammaDirs $gammaDirs
Write-Host "  $(@(Get-ChildItem $stagePath -Recurse -File).Count) files" -ForegroundColor Gray

# ── Deploy ───────────────────────────────────────────────────────────────────

if (-not $deployTo.Count) {
    Write-Host "`nNot deploying$(if ($Stage) { ' (-Stage)' } else { ' (-NoDeploy)' })" -ForegroundColor DarkYellow
} else {
    Write-Host "`nDeploying to $(($deployTo | ForEach-Object { $_.Name }) -join ', ') ..." -ForegroundColor Cyan
    foreach ($t in $deployTo) { Copy-XrrStageToInstall -Stage $stagePath -Target $t -SkipRuntime:$SkipRuntime }
}

# ── Zip ──────────────────────────────────────────────────────────────────────

if ($Zip) {
    $label = if ($ZipLabel) { $ZipLabel } else { (& git -C $xrr.Root rev-parse --short HEAD 2>$null) }
    if (-not $label) { $label = Get-Date -Format 'yyyyMMdd-HHmmss' }
    $zipOut = Join-Path (Split-Path $xrr.Root -Parent) "xrRazom-$(if ($All) { 'all' } else { $Config })-$label.zip"
    New-XrrFomod -Stage $stagePath -Version $label -Options $options
    Write-Host "`nCompressing -> $zipOut" -ForegroundColor Cyan
    New-XrrZip -SourceDir $stagePath -ZipPath $zipOut
    Write-Host "  $([math]::Round((Get-Item $zipOut).Length / 1MB, 1)) MB" -ForegroundColor Green
}

Write-Host "`nDone." -ForegroundColor Green
