<#
    The GAMMA (MO2) environment: host deploy, modlist registration, peer flatten.

    Kept separate because none of it resembles a vanilla install. GAMMA runs
    through Mod Organizer's USVFS, so "deploying" means writing into three
    different places with three different precedence rules, and a second player
    needs that virtual merge materialised on disk because one MO2 instance cannot
    drive two game processes.

    Environments are declared in build.local.ps1 as $XrrGammaEnvs - see
    build.local.example.ps1. Requires lib\xrr-common.ps1.
#>

# CreateHardLink has no .NET wrapper. The flatten needs it for ~130 GB of mod
# content that would otherwise have to be copied.
if (-not ('Win32.Hardlink' -as [type])) {
    Add-Type -Namespace Win32 -Name Hardlink -MemberDefinition @'
[DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern bool CreateHardLink(string lpFileName, string lpExistingFileName, IntPtr lpSecurityAttributes);
'@
}

# The game rewrites this one at runtime, so it can never be a shared inode.
$XrrMcmStore = 'configs\axr_options.ltx'

function Resolve-XrrGammaEnvs {
    <#
        Which GAMMA environments this run deploys to.

        Same contract as Resolve-XrrDeployTargets: no -Names means every Default
        one, naming them picks exactly those. A remote MO2 over SMB is therefore
        opt-in without needing a switch of its own.
    #>
    param(
        [Parameter(Mandatory = $true)][object] $Xrr,
        [string[]] $Names = @()
    )

    $declared = @($Xrr.GammaEnvs)
    if (-not $declared.Count) {
        throw "No GAMMA environments configured. Declare `$XrrGammaEnvs in $($Xrr.LocalConfig) - see build.local.example.ps1."
    }
    foreach ($e in $declared) {
        foreach ($field in 'Name', 'Mo2', 'Game') {
            if (-not $e.Contains($field)) { throw "GAMMA environment in $($Xrr.LocalConfig) is missing '$field'." }
        }
    }

    if ($Names.Count) {
        $chosen = @()
        foreach ($n in $Names) {
            $match = @($declared | Where-Object { $_.Name -eq $n })
            if (-not $match.Count) { throw "Unknown GAMMA environment '$n'. Declared: $((($declared | ForEach-Object { $_.Name }) -join ', '))" }
            $chosen += $match[0]
        }
    } else {
        $chosen = @($declared | Where-Object { $_.Contains('Default') -and $_.Default })
        if (-not $chosen.Count) { throw "No GAMMA environment is marked Default - name one with -To." }
    }

    return @($chosen | ForEach-Object {
        $env = [pscustomobject]@{
            Name    = $_.Name
            Mo2     = $_.Mo2
            Game    = $_.Game
            Bin     = (Join-Path $_.Game 'bin')
            Loose   = (Join-Path $_.Game 'gamedata')
            Mods    = (Join-Path $_.Mo2 'mods')
            Modlist = (Join-Path $_.Mo2 "profiles\$($Xrr.GammaProfile)\modlist.txt")
        }
        foreach ($p in @($env.Mo2, $env.Game, $env.Mods, $env.Modlist)) {
            if (-not (Test-Path -LiteralPath $p)) { throw "GAMMA environment '$($env.Name)': path missing - $p" }
        }
        $env
    })
}

function Set-XrrModlist {
    <#
        Register the co-op mod at top priority, idempotently.

        modlist.txt is stored HIGHEST priority first, '+' enabled. The co-op entry
        is always forced enabled at the top so its overrides win. Optional mods are
        forced on when asked for; otherwise whatever the user set in MO2 is left
        alone, and only entries whose folder is gone get dropped.

        This runs on every deploy because GAMMA's launcher resets the modlist by
        design - re-running the script is the repair.
    #>
    param(
        [Parameter(Mandatory = $true)][object]   $Env,
        [string[]] $Mo2Mods = @()
    )

    $out = New-Object System.Collections.Generic.List[string]
    $inserted = $false
    foreach ($l in [System.IO.File]::ReadAllLines($Env.Modlist)) {
        if ($l -in @("+$XrrCoopModName", "-$XrrCoopModName", "+$XrrObsoleteModName", "-$XrrObsoleteModName")) { continue }
        $out.Add($l)
        if (-not $inserted -and $l -match '^#') {      # right below MO2's header comment
            $out.Add("+$XrrCoopModName")
            $inserted = $true
        }
    }
    if (-not $inserted) { $out.Insert(0, "+$XrrCoopModName") }

    foreach ($mod in $XrrMods) {
        if (-not $mod.Mo2Name) { continue }
        $on  = $mod.Key -in $Mo2Mods
        $idx = $out.IndexOf("+$($mod.Mo2Name)")
        if ($idx -lt 0) { $idx = $out.IndexOf("-$($mod.Mo2Name)") }
        if ($on) {
            if ($idx -ge 0) { $out[$idx] = "+$($mod.Mo2Name)" }
            else { $out.Insert($out.IndexOf("+$XrrCoopModName") + 1, "+$($mod.Mo2Name)") }
        } elseif ($idx -ge 0 -and -not (Test-Path -LiteralPath (Join-Path $Env.Mods $mod.Mo2Name))) {
            $out.RemoveAt($idx)
        }
    }

    if (-not (Test-Path "$($Env.Modlist).xrr-backup")) { Copy-Item $Env.Modlist "$($Env.Modlist).xrr-backup" }
    [System.IO.File]::WriteAllLines($Env.Modlist, $out, (New-Object System.Text.UTF8Encoding($false)))
    Write-Host "  [$($Env.Name)] modlist: +$XrrCoopModName (top)$(if ($Mo2Mods.Count) { ', ' + (($Mo2Mods | ForEach-Object { '+' + (Get-XrrMod -Key $_ -Xrr $Xrr).Mo2Name }) -join ', ') })" -ForegroundColor Gray
}

function Deploy-XrrGammaEnv {
    <#
        Write into one GAMMA environment. Three destinations, three reasons:

        bin\      exes and the networking runtime load outside the VFS.
        gamedata\ the modded-exes companion goes LOOSE, merged not mirrored: it
                  must replace the older copies GAMMA ships in the same place, yet
                  still lose to every MO2 mod - which is right, because GAMMA mods
                  that deliberately override companion names keep winning.
        mods\     xrRazom's own gamedata is one MO2 mod, mirrored so deletions
                  propagate, and registered at top priority so its overrides win.
    #>
    param(
        [Parameter(Mandatory = $true)][object]   $Xrr,
        [Parameter(Mandatory = $true)][object]   $Env,
        [Parameter(Mandatory = $true)][string[]] $Configs,
        [string[]] $Mo2Mods = @(),
        [switch]   $SkipModlist
    )

    foreach ($cfg in $Configs) { Copy-XrrBuiltExe -Xrr $Xrr -Config $cfg -DestDir $Env.Bin }
    foreach ($f in $XrrRuntimeFiles) {
        $src = Join-Path $Xrr.XrrBinDir $f
        if (-not (Test-Path -LiteralPath $src)) { throw "Networking runtime missing from $($Xrr.XrrBinDir): $f" }
        Copy-Item $src $Env.Bin -Force
    }
    Copy-XrrEngineRuntime -Xrr $Xrr -DestDir $Env.Bin
    Write-Host "  [$($Env.Name)] bin: $($Configs.Count) exe(s) + runtime" -ForegroundColor Gray

    # /E not /MIR - the loose gamedata also holds GAMMA's own base files.
    Copy-XrrRobocopy -Source $Xrr.EngineGamedata -Dest $Env.Loose -What 'companion gamedata'
    Write-Host "  [$($Env.Name)] loose: modded-exes companion gamedata" -ForegroundColor Gray

    Copy-XrrRobocopy -Source (Get-XrrFlatGamedata -Xrr $Xrr) -Dest (Join-Path $Env.Mods "$XrrCoopModName\gamedata") `
                     -What $XrrCoopModName -ExtraArgs @('/MIR')
    Write-Host "  [$($Env.Name)] MO2 mod: $XrrCoopModName" -ForegroundColor Gray

    foreach ($key in $Mo2Mods) {
        $mod = Get-XrrMod -Key $key -Xrr $Xrr
        if (-not $mod.Mo2Name) { throw "'$key' has no MO2 mod name - GAMMA ships its own equivalent." }
        if (-not (Test-Path -LiteralPath $mod.Gamedata)) { throw "$($mod.Mo2Name) requested but source missing: $($mod.Gamedata)" }
        Copy-XrrRobocopy -Source $mod.Gamedata -Dest (Join-Path $Env.Mods "$($mod.Mo2Name)\gamedata") `
                         -What $mod.Mo2Name -ExtraArgs @('/MIR')
        if ($mod.Gamma) {
            Copy-XrrRobocopy -Source $mod.Gamma -Dest (Join-Path $Env.Mods "$($mod.Mo2Name)\gamedata") -What "$($mod.Mo2Name) gamma overlay"
        }
        Write-Host "  [$($Env.Name)] MO2 mod: $($mod.Mo2Name)$(if ($mod.Gamma) { ' + gamma overlay' })" -ForegroundColor Gray
    }

    $obsolete = Join-Path $Env.Mods $XrrObsoleteModName
    if (Test-Path -LiteralPath $obsolete) {
        Remove-Item -LiteralPath $obsolete -Recurse -Force
        Write-Host "  [$($Env.Name)] removed obsolete MO2 mod '$XrrObsoleteModName' (companion is loose now)" -ForegroundColor DarkYellow
    }

    if ($SkipModlist) {
        Write-Host "  [$($Env.Name)] modlist untouched (-SkipModlist)" -ForegroundColor DarkYellow
    } else {
        Set-XrrModlist -Env $Env -Mo2Mods $Mo2Mods
    }
}

# ── Peer flatten ─────────────────────────────────────────────────────────────

function Set-XrrPeerNickname {
    <#
        The peer's appdata is copied from the host's, so it arrives carrying the
        host's co-op nickname - and the host rejects a peer whose nickname matches
        its own. Set it here rather than leaving a manual rename to be redone after
        every flatten.
    #>
    param([string] $Store, [string] $Nick)

    if (-not (Test-Path -LiteralPath $Store)) { return }
    $enc = [Text.Encoding]::GetEncoding(28591)
    $txt = [IO.File]::ReadAllText($Store, $enc)
    # [^\r\n] rather than .*$ - in multiline mode $ sits before the \n, so .* would
    # swallow the \r and silently rewrite that one line's ending.
    $rx = '(?m)^(xrr_player_name[ \t]+)[^\r\n]*'
    if ([regex]::IsMatch($txt, $rx)) {
        $new = [regex]::Replace($txt, $rx, ('${1}' + $Nick))
    } else {
        if ($txt -and -not $txt.EndsWith("`n")) { $txt += "`r`n" }
        $new = $txt + "xrr_player_name $Nick`r`n"
    }
    if ($new -ne $txt) { [IO.File]::WriteAllText($Store, $new, $enc) }
    Write-Host "  peer nickname set to `"$Nick`"" -ForegroundColor Gray
}

function New-XrrHardLinkTree {
    <# Hardlink every file under Source to the same relative path under Dest. #>
    param([string] $Source, [string] $Dest)

    $linked = 0; $copied = 0
    foreach ($f in [System.IO.Directory]::EnumerateFiles($Source, '*', [System.IO.SearchOption]::AllDirectories)) {
        $dst = Join-Path $Dest $f.Substring($Source.Length + 1)
        [void][System.IO.Directory]::CreateDirectory([System.IO.Path]::GetDirectoryName($dst))
        if ([Win32.Hardlink]::CreateHardLink($dst, $f, [IntPtr]::Zero)) { $linked++ }
        else { Copy-Item -LiteralPath $f -Destination $dst -Force; $copied++ }
    }
    return @($linked, $copied)
}

function Get-XrrEnabledMods {
    <#
        Enabled, non-separator mod names in LOW -> HIGH priority order.
        modlist.txt stores HIGH -> LOW, so it is reversed.
    #>
    param([Parameter(Mandatory = $true)][object] $Env)

    $names = @(foreach ($l in [System.IO.File]::ReadAllLines($Env.Modlist)) {
        # GAMMA's own modlist can carry a trailing tab; a folder name never does.
        $l = $l.TrimEnd()
        if ($l -match '^\+(.+)$' -and $l -notmatch '_separator$') { $Matches[1] }
    })
    [array]::Reverse($names)
    return $names
}

function New-XrrPeerFlatten {
    <#
        Materialise the USVFS merge once, so a second player can launch without MO2.

        Layers low -> high: the loose base gamedata (including our companion
        files), each enabled mod in priority order, then MO2's overwrite folder.
        Later layers win; hashtable keys are case-insensitive, matching NTFS and
        VFS semantics. *.mohidden does not participate.

        Files are hardlinks, which is only safe because gamedata is read-only at
        runtime - hence the two exceptions: appdata is a real copy because the peer
        writes there, and the MCM store is copied because the game rewrites it and
        a shared inode would make every settings change on one machine rewrite the
        other's.

        A wrong or stale flatten cannot silently desync a session: the HELLO config
        fingerprint hard-rejects a mismatched peer at join.
    #>
    param(
        [Parameter(Mandatory = $true)][object] $Xrr,
        [Parameter(Mandatory = $true)][object] $Env,
        [Parameter(Mandatory = $true)][string] $PeerRoot
    )

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    if (Test-Path $PeerRoot) { Remove-Item $PeerRoot -Recurse -Force }
    New-Item -Path $PeerRoot -ItemType Directory -Force | Out-Null

    Get-ChildItem $Env.Game -File | Copy-Item -Destination $PeerRoot -Force   # fsgame.ltx etc.
    Copy-XrrRobocopy -Source $Env.Bin -Dest (Join-Path $PeerRoot 'bin') -What 'peer bin' -ExtraArgs @('/MIR')

    foreach ($d in @('db', 'tools')) {
        $src = Join-Path $Env.Game $d
        if (-not (Test-Path $src)) { continue }
        Write-Host "  cloning $d\ ..." -ForegroundColor Gray
        $r = New-XrrHardLinkTree -Source $src -Dest (Join-Path $PeerRoot $d)
        Write-Host "    $($r[0]) linked, $($r[1]) copied" -ForegroundColor DarkGray
    }

    # xrrazom_lan_id.bin is the install's network identity in GNS (no-Steam) mode;
    # copying the host's makes the peer claim it, and the host then drops the join
    # as a self-connection. Excluded so the peer mints a fresh one.
    $srcAppdata = Join-Path $Env.Game 'appdata'
    if (Test-Path $srcAppdata) {
        Copy-XrrRobocopy -Source $srcAppdata -Dest (Join-Path $PeerRoot 'appdata') `
                         -What 'peer appdata' -ExtraArgs @('/E', '/XF', 'xrrazom_lan_id.bin')
    }

    Write-Host '  resolving gamedata winners ...' -ForegroundColor Gray
    $layers = New-Object System.Collections.Generic.List[string]
    $layers.Add($Env.Loose)
    foreach ($m in Get-XrrEnabledMods -Env $Env) {
        $gd = Join-Path $Env.Mods "$m\gamedata"
        if (Test-Path -LiteralPath $gd) { $layers.Add($gd) }
    }
    $ow = Join-Path $Env.Mo2 'overwrite\gamedata'
    if (Test-Path $ow) { $layers.Add($ow) }

    $win = @{}
    foreach ($layer in $layers) {
        foreach ($f in [System.IO.Directory]::EnumerateFiles($layer, '*', [System.IO.SearchOption]::AllDirectories)) {
            if ($f.EndsWith('.mohidden', [System.StringComparison]::OrdinalIgnoreCase)) { continue }
            $win[$f.Substring($layer.Length + 1)] = $f
        }
    }

    Write-Host "  materializing $($win.Count) files ..." -ForegroundColor Gray
    $peerGd = Join-Path $PeerRoot 'gamedata'
    $linked = 0; $copied = 0
    foreach ($e in $win.GetEnumerator()) {
        $dst = Join-Path $peerGd $e.Key
        [void][System.IO.Directory]::CreateDirectory([System.IO.Path]::GetDirectoryName($dst))
        if ($e.Key -eq $XrrMcmStore) {
            Copy-Item -LiteralPath $e.Value -Destination $dst -Force; $copied++
        } elseif ([Win32.Hardlink]::CreateHardLink($dst, $e.Value, [IntPtr]::Zero)) { $linked++ }
        else { Copy-Item -LiteralPath $e.Value -Destination $dst -Force; $copied++ }
    }

    Set-XrrPeerNickname -Store (Join-Path $PeerRoot 'appdata\user.ltx') -Nick 'Peer'
    $sw.Stop()
    Write-Host ("  flatten done: {0} linked, {1} copied, {2} layers, {3:N0}s" -f `
                $linked, $copied, $layers.Count, $sw.Elapsed.TotalSeconds) -ForegroundColor Gray
}

function Update-XrrPeerOverlay {
    <#
        Fast path for script iteration: overlay only what this repo owns.

        The co-op mod is top priority, so a direct overlay always resolves the same
        as a full re-flatten of those paths. It cannot see anything else changing,
        so a full flatten is still required after a modlist change, a GAMMA mod
        update, or an edit to the companion gamedata - and the prune below only
        covers xrr_*.script, not other overrides we may have deleted.
    #>
    param(
        [Parameter(Mandatory = $true)][object] $Xrr,
        [Parameter(Mandatory = $true)][object] $Env,
        [Parameter(Mandatory = $true)][string] $PeerRoot
    )

    $peerGd = Join-Path $PeerRoot 'gamedata'
    if (-not (Test-Path $peerGd)) { throw "No peer flatten at $peerGd - run once without -SkipFlatten first." }

    $flat = Get-XrrFlatGamedata -Xrr $Xrr
    Copy-XrrRobocopy -Source $flat -Dest $peerGd -What 'peer overlay'

    $repo = @{}
    foreach ($f in Get-ChildItem (Join-Path $flat 'scripts\*.script')) { $repo[$f.Name] = $true }
    foreach ($f in Get-ChildItem (Join-Path $peerGd 'scripts\xrr_*.script') -ErrorAction SilentlyContinue) {
        if (-not $repo.ContainsKey($f.Name)) {
            Remove-Item $f.FullName -Force
            Write-Host "    - pruned $($f.Name)" -ForegroundColor DarkYellow
        }
    }
    Copy-XrrRobocopy -Source $Env.Bin -Dest (Join-Path $PeerRoot 'bin') -What 'peer bin' -ExtraArgs @('/MIR')
    Write-Host '  peer overlay done.' -ForegroundColor Gray
}
