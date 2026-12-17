<#
    Assembling a deployable tree: Anomaly\bin + Anomaly\gamedata + gamedata\ +
    db\mods\, plus options\ in a release bundle.

    One function, no notion of who is asking. A dev zip and a release bundle are
    stage-then-zip; a deploy is stage-then-copy-into-an-install. The
    variation lives in the arguments - which configs, which gamedata folders,
    which archives - so nothing downstream needs a flag saying which caller it is.
#>

function New-XrrStage {
    <#
        Build a deployable tree at -Dest and return that path.

        The tree is split: Anomaly\ (bin\ + the modded-exes companion, loose)
        merges into the game folder, while gamedata\ and db\ install like any
        other mod.

        GamedataDirs are merged in order, so a later one overrides an earlier one:
        @($xrr.XrrGamedata, $mcm) is a test install with MCM merged in.

        Options land under options\<Name>\, each a tree of its own (gamedata\ or
        db\mods\) that the release installer offers as a checkbox and a direct
        install copies by hand. An option carries Name plus Gamedata (a folder)
        or Db0 (an archive path); the unused one is empty.

        GammaDirs merge into gamma\gamedata, which only the installer's GAMMA
        answer installs; deploy never reads it.

        Everything missing is an error rather than a warning. A deployable that is
        silently short an exe or a db0 is the failure that looks valid and answers
        a different question.
    #>
    param(
        [Parameter(Mandatory = $true)][object]   $Xrr,
        [Parameter(Mandatory = $true)][string]   $Dest,
        [Parameter(Mandatory = $true)][string[]] $Configs,
        [Parameter(Mandatory = $true)][string[]] $GamedataDirs,
        [string[]] $Db0Paths = @(),
        [object[]] $Options = @(),
        [string[]] $GammaDirs = @()
    )

    if (Test-Path $Dest) { Remove-Item $Dest -Recurse -Force }
    $bin       = Join-Path $Dest 'Anomaly\bin'
    $companion = Join-Path $Dest 'Anomaly\gamedata'
    $gd        = Join-Path $Dest 'gamedata'
    $mods      = Join-Path $Dest 'db\mods'
    foreach ($d in @($bin, $companion, $gd)) { New-Item -Path $d -ItemType Directory -Force | Out-Null }
    if ($Db0Paths.Count) { New-Item -Path $mods -ItemType Directory -Force | Out-Null }

    foreach ($cfg in $Configs) {
        if (-not $XrrExeMap.Contains($cfg)) {
            throw "Unknown configuration '$cfg'. Known: $(($XrrExeMap.Keys) -join ', ')"
        }
        Copy-XrrBuiltExe -Xrr $Xrr -Config $cfg -DestDir $bin
    }

    # Dual-transport networking runtime: steam_api64.dll (Steam SDK, preferred)
    # plus GameNetworkingSockets.dll (standalone LAN / direct-IP fallback).
    foreach ($f in $XrrRuntimeFiles) {
        $src = Join-Path $Xrr.XrrBinDir $f
        if (-not (Test-Path -LiteralPath $src)) { throw "Networking runtime missing from $($Xrr.XrrBinDir): $f" }
        Copy-Item $src $bin -Force
    }
    Copy-XrrLicenses -Xrr $Xrr -DestDir $bin

    # Engine runtime DLLs from src\lib (Streamline / DLSS for SSS 24). The DX11 exes
    # hard-link sl.interposer.lib, so they do not start without sl.interposer.dll
    # beside them; GAMMA happens to ship these, vanilla Anomaly does not.
    $engineLib = Join-Path $Xrr.Root 'src\lib'
    if (-not (Test-Path -LiteralPath $engineLib)) { throw "Engine runtime libraries missing: $engineLib" }
    Copy-Item (Join-Path $engineLib '*') $bin -Recurse -Force

    if (-not (Test-Path -LiteralPath $Xrr.EngineGamedata)) { throw "Companion gamedata not found: $($Xrr.EngineGamedata)" }
    Copy-Item (Join-Path $Xrr.EngineGamedata '*') $companion -Recurse -Force

    foreach ($dir in $GamedataDirs) {
        if (-not (Test-Path -LiteralPath $dir)) { throw "Gamedata source not found: $dir" }
        Copy-Item (Join-Path $dir '*') $gd -Recurse -Force
    }

    foreach ($db in $Db0Paths) {
        if (-not (Test-Path -LiteralPath $db)) { throw "Archive not found: $db" }
        Copy-Item $db $mods -Force
    }

    foreach ($o in $Options) {
        $src = if ($o.Gamedata) { $o.Gamedata } else { $o.Db0 }
        if (-not (Test-Path -LiteralPath $src)) { throw "Option '$($o.Name)' source not found: $src" }
        $sub = Join-Path $Dest "options\$($o.Name)\$(if ($o.Gamedata) { 'gamedata' } else { 'db\mods' })"
        New-Item -Path $sub -ItemType Directory -Force | Out-Null
        if ($o.Gamedata) { Copy-Item (Join-Path $src '*') $sub -Recurse -Force }
        else             { Copy-Item $src $sub -Force }
    }

    foreach ($dir in $GammaDirs) {
        $sub = Join-Path $Dest 'gamma\gamedata'
        New-Item -Path $sub -ItemType Directory -Force | Out-Null
        Copy-Item (Join-Path $dir '*') $sub -Recurse -Force
    }

    return $Dest
}

function Get-XrrStagedConfigs {
    <#
        Which configurations a staged tree actually contains, by exe name.

        Read from the tree rather than from whatever flags produced it: with a
        reused stage the two can disagree, and it is the tree that ships.
    #>
    param([Parameter(Mandatory = $true)][string] $Stage)

    $bin = Join-Path $Stage 'Anomaly\bin'
    if (-not (Test-Path -LiteralPath $bin)) { return @() }
    $present = @(Get-ChildItem -LiteralPath $bin -Filter *.exe -File | ForEach-Object { $_.Name })
    return @($XrrExeMap.Keys | Where-Object { $XrrExeMap[$_] -in $present -and $_ -in $XrrAllConfigs })
}
