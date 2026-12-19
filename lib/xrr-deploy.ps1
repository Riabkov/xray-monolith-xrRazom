<#
    Optional layer: deploying a staged build into local game installs.

    Nothing in the base needs this. Orchestrators that never touch an install -
    release.ps1 above all - simply do not dot-source it, and a clone with no
    build.local.ps1 is unaffected.

        . "$PSScriptRoot\lib\xrr-deploy.ps1"
        $targets = Resolve-XrrDeployTargets -Xrr $xrr -Names $To

    Targets are declared in build.local.ps1 as $XrrDeployTargets; see
    build.local.example.ps1 for the shape.
#>

function Resolve-XrrDeployTargets {
    <#
        Turn the declared target list into the ones this run should deploy to.

        With no -Names, that is every target marked Default; naming targets picks
        exactly those, Default or not, which is how an intermittent install (an
        SMB share on another machine) stays opt-in without needing its own switch.

        Every returned target is verified to exist, because the failure mode worth
        preventing is a deploy that silently writes nowhere and leaves the install
        running yesterday's build.
    #>
    param(
        [Parameter(Mandatory = $true)][object] $Xrr,
        [string[]] $Names = @()
    )

    $declared = @($Xrr.DeployTargets)
    if (-not $declared.Count) {
        throw "No deploy targets configured. Declare `$XrrDeployTargets in $($Xrr.LocalConfig) - see build.local.example.ps1."
    }

    foreach ($t in $declared) {
        foreach ($field in 'Name', 'Root') {
            if (-not $t.Contains($field)) { throw "Deploy target in $($Xrr.LocalConfig) is missing '$field': $($t | ConvertTo-Json -Compress)" }
        }
    }

    if ($Names.Count) {
        $chosen = @()
        foreach ($n in $Names) {
            $match = @($declared | Where-Object { $_.Name -eq $n })
            if (-not $match.Count) {
                throw "Unknown deploy target '$n'. Declared: $((($declared | ForEach-Object { $_.Name }) -join ', '))"
            }
            $chosen += $match[0]
        }
    } else {
        $chosen = @($declared | Where-Object { $_.Contains('Default') -and $_.Default })
        if (-not $chosen.Count) {
            throw "No target in $($Xrr.LocalConfig) is marked Default - name one with -To. Declared: $((($declared | ForEach-Object { $_.Name }) -join ', '))"
        }
    }

    foreach ($t in $chosen) {
        if (-not (Test-Path -LiteralPath $t.Root)) {
            throw "Deploy target '$($t.Name)' does not exist: $($t.Root)"
        }
    }

    return @($chosen | ForEach-Object {
        [pscustomobject]@{
            Name     = $_.Name
            Root     = $_.Root
            Bin      = (Join-Path $_.Root 'bin')
            Gamedata = (Join-Path $_.Root 'gamedata')
            Mods     = (Join-Path $_.Root 'db\mods')
            IsRemote = ([string]$_.Root).StartsWith('\\')
        }
    })
}

function Copy-XrrStageToInstall {
    <#
        Mirror a staged tree into one install.

        Deploying the same tree the release zips are cut from is the point: a test
        install and a shipped bundle cannot drift apart if neither is assembled
        separately.

        Expects the split stage (Anomaly\bin, Anomaly\gamedata, gamedata\, db\).
        Both gamedata halves land in the install's one gamedata\, the companion
        first, so xrRazom's files win a name clash.

        Scripts are pruned rather than merged. Whatever the stage does not carry
        is removed from the install, so dropping a mod - or renaming a script -
        cannot leave a stale copy behind that the Lua VM keeps loading. Only
        *.script is pruned; configs and textures are overlaid, because the base
        game keeps none of those loose for us to confuse.
    #>
    param(
        [Parameter(Mandatory = $true)][string] $Stage,
        [Parameter(Mandatory = $true)][object] $Target,
        [switch] $SkipRuntime
    )

    $label = $Target.Name
    foreach ($d in @($Target.Bin, $Target.Gamedata, $Target.Mods)) {
        if (-not (Test-Path $d)) { New-Item -Path $d -ItemType Directory -Force | Out-Null }
    }

    $stageBin = Join-Path $Stage 'Anomaly\bin'
    foreach ($f in Get-ChildItem -LiteralPath $stageBin -File) {
        # The runtime DLLs are the ones a running game holds open, so they get
        # their own opt-out; the exes are replaced whatever happens.
        if ($SkipRuntime -and ($f.Name -in $XrrRuntimeFiles -or $f.Name -in $XrrEngineRuntimeFiles)) { continue }
        Copy-Item $f.FullName (Join-Path $Target.Bin $f.Name) -Force
    }
    Write-Host "  [$label] bin updated" -ForegroundColor Gray

    $keep = @{}
    foreach ($stageGd in @((Join-Path $Stage 'Anomaly\gamedata'), (Join-Path $Stage 'gamedata'))) {
        Copy-Item (Join-Path $stageGd '*') $Target.Gamedata -Recurse -Force
        foreach ($f in Get-ChildItem (Join-Path $stageGd 'scripts\*.script') -ErrorAction SilentlyContinue) { $keep[$f.Name] = $true }
    }
    $pruned = 0
    foreach ($f in Get-ChildItem (Join-Path $Target.Gamedata 'scripts\*.script') -ErrorAction SilentlyContinue) {
        if (-not $keep.ContainsKey($f.Name)) {
            Remove-Item $f.FullName -Force
            Write-Host "    - pruned $($f.Name)" -ForegroundColor DarkYellow
            $pruned++
        }
    }
    Write-Host "  [$label] gamedata updated ($($keep.Count) scripts, $pruned pruned)" -ForegroundColor Gray

    $stageMods = Join-Path $Stage 'db\mods'
    $db0 = @(Get-ChildItem (Join-Path $stageMods '*.db0') -ErrorAction SilentlyContinue)
    foreach ($f in $db0) { Copy-Item $f.FullName (Join-Path $Target.Mods $f.Name) -Force }
    Write-Host "  [$label] db\mods updated ($($db0.Count) archives)" -ForegroundColor Gray

    # A leftover archive would keep serving files its loose successor no longer
    # carries.
    foreach ($name in $XrrLegacyDb0) {
        $legacy = Join-Path $Target.Mods $name
        if (Test-Path -LiteralPath $legacy) {
            Remove-Item -LiteralPath $legacy -Force
            Write-Host "    - removed $name (ships loose now)" -ForegroundColor DarkYellow
        }
    }
    foreach ($rel in $XrrLegacyLoose) {
        $legacy = Join-Path $Target.Gamedata $rel
        if (Test-Path -LiteralPath $legacy) {
            Remove-Item -LiteralPath $legacy -Force
            Write-Host "    - removed $rel (dropped by its mod)" -ForegroundColor DarkYellow
        }
    }
}
