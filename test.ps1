<#
.SYNOPSIS
    Run a scripted in-game test against the deployed host (and optionally peer)
    install, then collect and judge the logs.

.DESCRIPTION
    Dev-only. The runner, tools\xrr_test\modxml_xrr_test.script, is copied into
    each install for the run and removed afterwards; no stage copies tools\, so
    neither the runner nor this script can reach a release zip. A leftover copy
    is inert without -xrr_test on the command line, and the next build.ps1 deploy
    prunes it anyway.

    Each install gets appdata\xrr_test.ltx (its user.ltx plus forced test
    settings) via -ltx, so the user's own user.ltx is never written.

    The test file returns { save = "<host save>", host = fn(t), peer = fn(t) };
    see tools\xrr_test\README.md for the t API.

    Logs: each install's existing log is moved into the run folder before
    launch (the engine truncates it), and the fresh one is copied there after.

    A role whose install is on another PC (a \\server\share root) is launched by
    tools\xrr_test\remote_agent.ps1 running on that PC; see the README.

.PARAMETER Test
    Path to the test .lua file.

.PARAMETER Suite
    Run tools\xrr_test\suites\<name>.txt instead: a `save <name>` line, then
    test names in run order, all in one launch. A `---` line starts another
    world, which may have its own save line: the host loads it in the running
    game. A failed or aborted test ends only itself; a crash, a stall or a peer
    lost mid-world ends the launch, and the tests it never reached are
    relaunched.

.PARAMETER From
    With -Suite: start at this test.

.PARAMETER Isolated
    With -Suite: run each test in a launch of its own.

.PARAMETER NoRelaunch
    With -Suite: do not relaunch the rest of a launch that ends early.

.PARAMETER Launch
    With -Suite: run only the n-th world of the suite file (1-based).

.PARAMETER Peer
    Also launch the peer install; it connects once the host reports READY.

.PARAMETER HostTarget / PeerTarget
    $XrrDeployTargets names from build.local.ps1. Default: host / peer.

.PARAMETER Gamma
    Run in the GAMMA environment instead: the host is the $XrrGammaEnvs row named
    -GammaEnv (default: the Default one), launched through its MO2 on the
    $XrrGammaProfile profile; the peer is the $XrrGammaPeerRoot flatten, launched
    directly, or the -GammaPeerEnv row through its MO2. The runner then attaches
    to the game process. An MO2 this run started is closed at the end. Run
    build_gamma.ps1 first.

.PARAMETER Peer2
    A second peer, connecting once the first reports READY: a $XrrDeployTargets name,
    or with -Gamma a $XrrGammaEnvs name. It runs the test's peer function.

.PARAMETER ExtraArgs
    Appended to every role's command line, for a test's own options (e.g. "-xrr_stress 40").

.PARAMETER Exe
    Exe in the install's bin\. Default: AnomalyDX11AVX.exe.

.PARAMETER TimeoutSec
    Wall-clock limit for the whole run, load screens included; stragglers are killed.

.PARAMETER Save
    Host save to load instead of the test file's own, e.g. the GAMMA fixture for a
    test written against a vanilla one.

.PARAMETER PhaseAssertOff
    Force xrr_phase_assert 0 on every role: an illegal phase edge is logged and
    taken instead of asserting, so one launch shows them all. Either way a role
    whose log holds an illegal-edge line fails.

.EXAMPLE
    .\test.ps1 -Test tools\xrr_test\tests\smoke.lua
    .\test.ps1 -Test tools\xrr_test\tests\smoke.lua -Peer
    .\test.ps1 -Test tools\xrr_test\tests\smoke.lua -Peer -PeerTarget remote
    .\test.ps1 -Test tools\xrr_test\tests\squad_rows.lua -Peer -Gamma
    .\test.ps1 -Test tools\xrr_test\tests\squad_rows.lua -Peer -Gamma -GammaPeerEnv remote
    .\test.ps1 -Test tools\xrr_test\tests\smoke.lua -Peer -Gamma -Peer2 remote
#>
param(
    [string] $Test = '',
    [string] $Suite = '',
    [string] $From = '',
    [switch] $Isolated,
    [switch] $NoRelaunch,
    [int] $Launch = 0,
    [switch] $Peer,
    [string] $HostTarget = 'host',
    [string] $PeerTarget = 'peer',
    [switch] $Gamma,
    [string] $GammaEnv = '',
    [string] $GammaPeerEnv = '',
    [string] $Peer2 = '',
    [string] $ExtraArgs = '',
    [string] $Exe = 'AnomalyDX11AVX.exe',
    [int] $TimeoutSec = 600,
    [string] $Save = '',
    [switch] $PhaseAssertOff
)

$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\lib\xrr-common.ps1"
. "$PSScriptRoot\lib\xrr-deploy.ps1"
. "$PSScriptRoot\lib\xrr-gamma.ps1"

# Behind a locked desktop both games drop to a few frames a second, which voids the run.
# The request holds the display on, so the idle lock never starts; it ends with this process.
Add-Type -Namespace Xrr -Name Power -MemberDefinition `
    '[DllImport("kernel32.dll")] public static extern uint SetThreadExecutionState(uint esFlags);'
[void][Xrr.Power]::SetThreadExecutionState([uint32]2147483651)   # ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED

$xrr     = Initialize-XrrBuild -Root $PSScriptRoot -Quiet
$runner  = Join-Path $PSScriptRoot 'tools\xrr_test\modxml_xrr_test.script'
$agentPs = Join-Path $PSScriptRoot 'tools\xrr_test\remote_agent.ps1'
$stamp   = Get-Date -Format 'yyyyMMdd-HHmmss'

# This run's own switches, for re-invoking the script on a slice of the suite.
$passOn = @{}
foreach ($kv in $PSBoundParameters.GetEnumerator()) {
    if ($kv.Key -notin 'Test', 'Suite', 'From', 'Isolated', 'Launch', 'TimeoutSec') { $passOn[$kv.Key] = $kv.Value }
}

$suiteTests = @()
if ($Suite) {
    if ($Test) { throw '-Test and -Suite are exclusive.' }
    $suiteFile = Join-Path $PSScriptRoot "tools\xrr_test\suites\$Suite.txt"
    if (-not (Test-Path -LiteralPath $suiteFile)) { throw "No suite $suiteFile" }
    # A `---` line starts the next world; a save line before the first test is every world's default.
    $fileSave = ''
    $launches = @(@{ Save = ''; Tests = @() })
    foreach ($line in Get-Content -LiteralPath $suiteFile) {
        $l = ($line -replace '#.*$', '').Trim()
        if (-not $l) { continue }
        if ($l -eq '---') { $launches += @{ Save = ''; Tests = @() }; continue }
        if ($l -match '^save\s+(.+)$') {
            if ($launches.Count -eq 1 -and -not $launches[0].Tests.Count) { $fileSave = $Matches[1] } else { $launches[-1].Save = $Matches[1] }
            continue
        }
        $f = Join-Path $PSScriptRoot "tools\xrr_test\tests\$($l -replace '\.lua$', '').lua"
        if (-not (Test-Path -LiteralPath $f)) { throw "Suite $Suite names $l, but there is no $f" }
        $launches[-1].Tests += $f
    }
    $launches = @($launches | Where-Object { $_.Tests.Count })
    foreach ($ln in $launches) {
        if ($Save) { $ln.Save = $Save } elseif (-not $ln.Save) { $ln.Save = $fileSave }
        if (-not $ln.Save) { throw "Suite $Suite has a world with no save line." }
    }
    if ($Launch) {
        if ($Launch -gt $launches.Count) { throw "Suite $Suite has $($launches.Count) worlds." }
        $launches = @($launches[$Launch - 1])
        $passOn.Launch = $Launch
    }
    if ($From) {
        $fromName = $From -replace '\.lua$', ''
        $at = -1
        for ($i = 0; $i -lt $launches.Count -and $at -lt 0; $i++) {
            $names = @($launches[$i].Tests | ForEach-Object { [IO.Path]::GetFileNameWithoutExtension($_) })
            $j = [array]::IndexOf($names, $fromName)
            if ($j -ge 0) { $at = $i; $launches[$i].Tests = @($launches[$i].Tests | Select-Object -Skip $j) }
        }
        if ($at -lt 0) { throw "Suite $Suite has no test $From" }
        $launches = @($launches | Select-Object -Skip $at)
    }
    if ($Isolated) {
        $allOk = $true
        foreach ($ln in $launches) {
            $p = $passOn.Clone()
            $p.Remove('Launch')
            $p.Save = $ln.Save
            foreach ($f in $ln.Tests) {
                & $PSCommandPath -Test $f @p
                if ($LASTEXITCODE -ne 0) { $allOk = $false }
            }
        }
        exit $(if ($allOk) { 0 } else { 1 })
    }
    # The first world's save is on the command line; each later one is a "--- <save>" list line.
    $Save = $launches[0].Save
    $suiteTests = @($launches | ForEach-Object { $_.Tests })
    $suiteList = @(for ($i = 0; $i -lt $launches.Count; $i++) {
        if ($i) { "--- $($launches[$i].Save)" }
        $launches[$i].Tests | ForEach-Object { Split-Path $_ -Leaf }
    })
    if (-not $PSBoundParameters.ContainsKey('TimeoutSec')) {
        # A backstop only: the per-test clock below normally fires first.
        $TimeoutSec = 300 + 300 * ([int][bool]$Peer + [int][bool]$Peer2) + 180 * ($launches.Count - 1)
        foreach ($f in $suiteTests) {
            $TimeoutSec += $(if ((Get-Content -LiteralPath $f -Raw) -match '\btimeout\s*=\s*(\d+)') { [int]$Matches[1] } else { 300 })
        }
    }
    $outDir = Join-Path $PSScriptRoot "_build\_test\$stamp-suite-$Suite$(if ($Launch) { "-$Launch" })"
} else {
    if (-not $Test) { throw 'Give -Test <file> or -Suite <name>.' }
    $Test   = (Resolve-Path -LiteralPath $Test).Path
    $outDir = Join-Path $PSScriptRoot "_build\_test\$stamp-$([IO.Path]::GetFileNameWithoutExtension($Test))"
}
New-Item -ItemType Directory -Path $outDir -Force | Out-Null

# The runner reads the suite as file names beside its list, so a remote role gets the same folder.
if ($suiteTests.Count) {
    $suiteDir = Join-Path $outDir 'suite'
    New-Item -ItemType Directory -Path $suiteDir -Force | Out-Null
    $suiteTests | ForEach-Object { Copy-Item -LiteralPath $_ -Destination $suiteDir }
    Set-Content -LiteralPath (Join-Path $suiteDir 'list.txt') -Encoding ascii -Value $suiteList
}

# keypress_on_start would hold every run on "press any key" with game time frozen.
$forced = @{
    host = @('g_always_active on', 'keypress_on_start off', 'log_timestamps 1', 'xrr_host_session on', 'xrr_host_steam off')
    peer = @('g_always_active on', 'keypress_on_start off', 'log_timestamps 1')
}
$forced.peer2 = $forced.peer
if ($PhaseAssertOff) { foreach ($k in @($forced.Keys)) { $forced[$k] += 'xrr_phase_assert 0' } }

if ($Peer2 -and -not $Peer) { throw '-Peer2 needs -Peer.' }
$roles = @(@{ Role = 'host'; Target = $HostTarget })
if ($Peer)  { $roles += @{ Role = 'peer'; Target = $PeerTarget } }
if ($Peer2) { $roles += @{ Role = 'peer2'; Target = $Peer2 } }

function Resolve-GammaInstall([string] $Role) {
    $envName = switch ($Role) { 'host' { $GammaEnv } 'peer' { $GammaPeerEnv } default { $Peer2 } }
    if ($Role -eq 'host' -or $envName) {
        $e = @(Resolve-XrrGammaEnvs -Xrr $xrr -Names @($envName | Where-Object { $_ }))[0]
        return [pscustomobject]@{ Name = "gamma-$($e.Name)"; Root = $e.Game; Bin = $e.Bin; Gamedata = $e.Loose
                                  Mo2 = Join-Path $e.Mo2 'ModOrganizer.exe'; IsRemote = $e.Game.StartsWith('\\') }
    }
    $root = $xrr.GammaPeerRoot
    if (-not $root -or -not (Test-Path -LiteralPath $root)) { throw "No GAMMA peer install: set `$XrrGammaPeerRoot in $($xrr.LocalConfig)." }
    return [pscustomobject]@{ Name = 'gamma-peer'; Root = $root; Bin = Join-Path $root 'bin'
                              Gamedata = Join-Path $root 'gamedata'; Mo2 = $null; IsRemote = $false }
}

function Read-SharedText([string] $Path) {
    if (-not $Path -or -not (Test-Path -LiteralPath $Path)) { return '' }
    $fs = [IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite')
    try { (New-Object IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Dispose() }
}

function Write-Atomic([string] $Path, [string] $Text) {
    [IO.File]::WriteAllText("$Path.tmp", $Text)
    Move-Item -LiteralPath "$Path.tmp" -Destination $Path -Force
}

# --- remote roles -------------------------------------------------------------
# The agent sits in <share root>\xrr_test_agent\ and expands {share} to that
# share's local path, so no UNC-to-drive mapping is guessed here.

function Get-AgentPath($r, [string] $Path) {
    if (-not $Path.StartsWith($r.Share, [StringComparison]::OrdinalIgnoreCase)) {
        throw "$Path is not on $($r.Share), the share $($r.Install.Name)'s agent serves."
    }
    '{share}' + $Path.Substring($r.Share.Length)
}

function Assert-Agent($r) {
    New-Item -ItemType Directory -Path $r.Agent -Force | Out-Null
    $want  = (Get-FileHash -LiteralPath $agentPs -Algorithm SHA256).Hash
    $there = Join-Path $r.Agent 'remote_agent.ps1'
    $stale = -not (Test-Path -LiteralPath $there) -or (Get-FileHash -LiteralPath $there -Algorithm SHA256).Hash -ne $want
    if ($stale) { Copy-Item -LiteralPath $agentPs -Destination $there -Force }
    # Compared across a read 3 s apart, so the two PCs' clocks never meet.
    $alive = Join-Path $r.Agent 'agent.alive'
    $read = { $s = Read-SharedText $alive; if (-not $s) { Start-Sleep -Milliseconds 200; $s = Read-SharedText $alive }; $s }
    $a = & $read; Start-Sleep -Seconds 3; $b = & $read
    $hint = "on that PC run: powershell -NoProfile -ExecutionPolicy Bypass -File <its path of $there>"
    if (-not $b -or $a -eq $b) { throw "No xrr_test agent is running for $($r.Share) - $hint" }
    if (-not $b.Trim().EndsWith($want)) { throw "The xrr_test agent for $($r.Share) runs an old remote_agent.ps1 (now updated) - restart it; $hint" }
}

# The route the OS would pick toward the remote PC; a UDP connect sends nothing.
function Get-LanAddressToward([string] $Server) {
    $u = New-Object Net.Sockets.UdpClient
    try { $u.Connect($Server, 27015); $u.Client.LocalEndPoint.Address.ToString() } finally { $u.Dispose() }
}

function Get-ServerAddress([string] $Server) {
    @([Net.Dns]::GetHostAddresses($Server) | Where-Object { $_.AddressFamily -eq 'InterNetwork' })[0].ToString()
}

# A remote install's log is named after a user this PC does not know: every
# xray_*.log is moved aside before launch, so the one that appears is the run's.
function Get-RoleLog($r) {
    if (-not $r.Install.IsRemote) { return $r.Log }
    Get-ChildItem -LiteralPath $r.LogDir -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -like 'xray_*.log' } | Sort-Object LastWriteTimeUtc |
        Select-Object -Last 1 -ExpandProperty FullName
}

# --- per-role process handling (local Process or agent job files) ---------------

function Test-RoleExited($r) {
    if ($r.Proc) { return $r.Proc.HasExited }
    (Test-Path -LiteralPath "$($r.Job).exited") -or (Test-Path -LiteralPath "$($r.Job).error")
}

function Get-RoleExitCode($r) {
    if ($r.Proc) { return $r.Proc.ExitCode }
    $f = "$($r.Job).exited"
    if (Test-Path -LiteralPath $f) { [int](Read-SharedText $f).Trim() } else { $null }
}

function Wait-Role($r, [int] $Ms) {
    if ($r.Proc) { return $r.Proc.WaitForExit($Ms) }
    $until = (Get-Date).AddMilliseconds($Ms)
    while (-not (Test-RoleExited $r)) {
        if ((Get-Date) -gt $until) { return $false }
        Start-Sleep -Seconds 1
    }
    $true
}

function Stop-Role($r) {
    if ($r.Proc) { Stop-Process -Id $r.Proc.Id -Force; return }
    Write-Atomic "$($r.Job).kill" ''
    if (-not (Wait-Role $r 20000)) { Write-Host "[$($r.Role)] the agent did not confirm the kill" -ForegroundColor Red }
}

function Get-Mo2Args([string] $ExePath, [string] $ArgLine) {
    # MO2 hands -a to the game as its whole command line: inner quotes are escaped.
    "-p `"$($xrr.GammaProfile)`" run `"$ExePath`" -a `"$($ArgLine.Replace('"', '\"'))`""
}

foreach ($r in $roles) {
    $t = if ($Gamma) { Resolve-GammaInstall $r.Role } else { @(Resolve-XrrDeployTargets -Xrr $xrr -Names $r.Target)[0] }
    $r.Install = $t
    $r.ExePath = Join-Path $t.Bin $Exe
    $r.Log     = Join-Path $t.Root "appdata\logs\xray_$env:USERNAME.log"
    if (-not (Test-Path -LiteralPath $r.ExePath)) { throw "No $Exe in $($t.Bin)" }
    if ($t.IsRemote) {
        if ($t.Root -notmatch '^(\\\\([^\\]+)\\[^\\]+)') { throw "Cannot tell the share of $($t.Root)." }
        $r.Share  = $Matches[1]
        $r.Server = $Matches[2]
        $r.Agent  = Join-Path $r.Share 'xrr_test_agent'
        $r.RunDir = Join-Path $r.Agent "$stamp-$($r.Role)"
        $r.Job    = $r.RunDir
        $r.LogDir = Join-Path $t.Root 'appdata\logs'
    }
}

$roots = @($roles | ForEach-Object { $_.Install.Root.TrimEnd('\').ToLowerInvariant() })
if (($roots | Sort-Object -Unique).Count -lt $roots.Count) {
    throw "Two roles resolve to one install: $(($roles | ForEach-Object { "$($_.Role)=$($_.Install.Root)" }) -join ', ')"
}

$remote = @($roles | Where-Object { $_.Install.IsRemote })
foreach ($r in $remote) { Assert-Agent $r }
if ($remote.Count) {
    # Copy-Item keeps a file's mtime, so one build deployed twice matches exactly.
    $stamps = @($roles | ForEach-Object { (Get-Item -LiteralPath $_.ExePath).LastWriteTimeUtc })
    if (($stamps | Sort-Object -Unique).Count -gt 1) {
        $roles | ForEach-Object { Write-Host "  WARNING $($_.Role) $Exe built $((Get-Item -LiteralPath $_.ExePath).LastWriteTime) ($($_.Install.Name))" -ForegroundColor Yellow }
        Write-Host '  WARNING the installs run different builds - deploy to both (-To) before trusting this run' -ForegroundColor Yellow
    }
}

foreach ($r in $roles | Select-Object -Skip 1) {
    if ($roles[0].Install.IsRemote) { $r.Connect = "$(Get-ServerAddress $roles[0].Server):27015" }
    elseif ($r.Install.IsRemote)    { $r.Connect = "$(Get-LanAddressToward $r.Server):27015" }
}

function Start-Role($r) {
    $appdata = Join-Path $r.Install.Root 'appdata'
    # Byte copy: user.ltx is ANSI and may carry a non-ASCII player name.
    $ltx = Join-Path $appdata 'xrr_test.ltx'
    Copy-Item -LiteralPath (Join-Path $appdata 'user.ltx') -Destination $ltx -Force
    Add-Content -LiteralPath $ltx -Value $forced[$r.Role] -Encoding ascii

    Copy-Item -LiteralPath $runner -Destination (Join-Path $r.Install.Gamedata 'scripts') -Force

    # tests\repl.lua takes its commands from here; other tests ignore it.
    if ($r.Install.IsRemote) {
        foreach ($f in @(Get-ChildItem -LiteralPath $r.LogDir -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -like 'xray_*.log' })) {
            Move-Item -LiteralPath $f.FullName -Destination (Join-Path $outDir "$($r.Role)-previous-$($f.Name)") -Force
        }
        $repl = Join-Path $r.RunDir 'repl'
        New-Item -ItemType Directory -Path $repl -Force | Out-Null
        New-Item -ItemType Directory -Path (Join-Path $outDir 'repl') -Force | Out-Null
        Set-Content -LiteralPath (Join-Path $outDir "repl\$($r.Role).link") -Value $repl -Encoding utf8
        if ($suiteTests.Count) {
            Copy-Item -LiteralPath $suiteDir -Destination $r.RunDir -Recurse
            $testArg = Get-AgentPath $r (Join-Path $r.RunDir 'suite\list.txt')
        } else {
            Copy-Item -LiteralPath $Test -Destination $r.RunDir
            $testArg = Get-AgentPath $r (Join-Path $r.RunDir (Split-Path $Test -Leaf))
        }
        $replArg = Get-AgentPath $r $repl
    } else {
        if (Test-Path -LiteralPath $r.Log) {
            Move-Item -LiteralPath $r.Log -Destination (Join-Path $outDir "$($r.Role)-previous.log") -Force
        }
        $repl = Join-Path $outDir "repl\$($r.Role)"
        New-Item -ItemType Directory -Path $repl -Force | Out-Null
        $testArg = if ($suiteTests.Count) { Join-Path $suiteDir 'list.txt' } else { $Test }
        $replArg = $repl
    }
    $r.Repl = $repl

    $testFlag = if ($suiteTests.Count) { '-xrr_suite' } else { '-xrr_test' }
    $argLine = "-ltx xrr_test.ltx -nointro -no_focus -xrr_role $($r.Role) -xrr_peers $($roles.Count - 1) -xrr_run $stamp $testFlag `"$testArg`" -xrr_repl `"$replArg`""
    if ($Save) { $argLine += " -xrr_save `"$Save`"" }
    if ($ExtraArgs) { $argLine += " $ExtraArgs" }
    if ($r.Connect) { $argLine += " -xrr_connect $($r.Connect)" }
    Write-Host "[$($r.Role)] $($r.ExePath) $argLine" -ForegroundColor Cyan
    if ($r.Install.IsRemote) {
        Start-RemoteRole $r $argLine
    } elseif ($r.Install.Mo2) {
        Start-Mo2Game $r $argLine
        $null = $r.Proc.Handle
    } else {
        $r.Proc = Start-Process -FilePath $r.ExePath -ArgumentList $argLine -WorkingDirectory $r.Install.Bin -PassThru
        # Without a cached handle, ExitCode reads back $null once the process is gone.
        $null = $r.Proc.Handle
    }
}

function Start-RemoteRole($r, [string] $argLine) {
    $job = if ($r.Install.Mo2) {
        $exe = Get-AgentPath $r $r.ExePath
        @{ exe = Get-AgentPath $r $r.Install.Mo2; args = Get-Mo2Args $exe $argLine
           cwd = Get-AgentPath $r (Split-Path $r.Install.Mo2); game = $exe }
    } else {
        @{ exe = Get-AgentPath $r $r.ExePath; args = $argLine; cwd = Get-AgentPath $r $r.Install.Bin }
    }
    Write-Atomic "$($r.Job).job" (ConvertTo-Json $job -Compress)
    $until = (Get-Date).AddSeconds(150)
    while (-not (Test-Path -LiteralPath "$($r.Job).started")) {
        if (Test-Path -LiteralPath "$($r.Job).error") { throw "[$($r.Role)] the agent could not launch: $(Read-SharedText "$($r.Job).error")" }
        if ((Get-Date) -gt $until) {
            # Left behind, the next agent start would launch it.
            Remove-Item -LiteralPath "$($r.Job).job" -Force -ErrorAction SilentlyContinue
            throw "[$($r.Role)] the agent did not take the job within 150 s."
        }
        Start-Sleep -Seconds 1
    }
    $r.Started = $true
    Write-Host "[$($r.Role)] started on $($r.Server), pid $((Read-SharedText "$($r.Job).started").Trim())" -ForegroundColor DarkGray
}

# MO2 starts the game inside its VFS and keeps running, so the role's process is
# the game's own, found by its path.
$script:mo2Started = $null
function Start-Mo2Game($r, [string] $argLine) {
    $name = [IO.Path]::GetFileNameWithoutExtension($r.ExePath)
    $running = { @(Get-Process -Name $name -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $r.ExePath }) }
    if ((& $running).Count) { throw "$($r.ExePath) is already running." }
    $mo2Name = [IO.Path]::GetFileNameWithoutExtension($r.Install.Mo2)
    $mo2Was  = @(Get-Process -Name $mo2Name -ErrorAction SilentlyContinue).Count
    $mo2Args = Get-Mo2Args $r.ExePath $argLine
    Write-Host "[$($r.Role)] via $($r.Install.Mo2) $mo2Args" -ForegroundColor DarkGray
    # Minimized: the game gets -no_focus, but MO2's own window and lock dialog would still take focus.
    $mo2 = Start-Process -FilePath $r.Install.Mo2 -ArgumentList $mo2Args -WorkingDirectory (Split-Path $r.Install.Mo2) -WindowStyle Minimized -PassThru
    if (-not $mo2Was) { $script:mo2Started = $mo2 }
    $until = (Get-Date).AddSeconds(120)
    while (-not ($p = (& $running) | Select-Object -First 1)) {
        if ((Get-Date) -gt $until) { throw "MO2 did not start $($r.ExePath) within 120 s." }
        Start-Sleep -Seconds 1
    }
    $r.Proc = $p
}

# Reads what the role's log gained since the last call and tracks its open test,
# so a role that stops ticking (a dead actor, a hung load) is caught per test.
function Update-RoleProgress($r) {
    $log = Get-RoleLog $r
    if (-not $log -or -not (Test-Path -LiteralPath $log)) { return }
    $fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
    try {
        if ($fs.Length -lt $r.Offset) { $r.Offset = 0; $r.Pending = '' }
        $null = $fs.Seek([long]$r.Offset, 'Begin')
        $text = (New-Object IO.StreamReader($fs, [Text.Encoding]::Default)).ReadToEnd()
        $r.Offset = $fs.Length
    } finally { $fs.Dispose() }
    $parts = ($r.Pending + $text) -split "`n"
    $r.Pending = $parts[-1]
    foreach ($line in $parts | Select-Object -SkipLast 1) {
        # A RESUME keeps its BEGIN's clock, so a test that reloads without end still stalls.
        if ($line -cmatch "\[xrr_test\]\[$($r.Role)\] (BEGIN|RESUME) (\S+) timeout=(\d+)") {
            if ($Matches[1] -eq 'BEGIN' -or $r.OpenTest -ne $Matches[2]) {
                $r.OpenUntil = (Get-Date).AddSeconds([int]$Matches[3] + 60)
            }
            $r.OpenTest = $Matches[2]
        } elseif ($line -cmatch "\[xrr_test\]\[$($r.Role)\] LOAD \S+ for (\S+)") {
            # A world load and its peers' join, up to the next world's BEGIN.
            $r.OpenTest  = "the world load before $($Matches[1])"
            $r.OpenUntil = (Get-Date).AddSeconds(420)
        } elseif ($line -cmatch "\[xrr_test\]\[$($r.Role)\] READY") {
            $r.Ready = $true
        } elseif ($line -cmatch "\[xrr_test\]\[$($r.Role)\] END ") {
            $r.OpenTest = $null
        } elseif ($line -cmatch "\[xrr_test\]\[$($r.Role)\] DONE ") {
            $r.Progress = $line
        }
    }
}

$deadline = (Get-Date).AddSeconds($TimeoutSec)
$script:stalled = $null
foreach ($r in $roles) { $r.Offset = 0; $r.Pending = '' }
try {
    # Every role boots at once; a peer connects only once the role before it is READY
    # (its `join` file), so the peers join one at a time.
    foreach ($r in $roles) { Start-Role $r }

    while (@($roles | Where-Object { -not (Test-RoleExited $_) }).Count) {
        $now = Get-Date
        foreach ($r in $roles) { Update-RoleProgress $r }
        for ($i = 1; $i -lt $roles.Count; $i++) {
            if (-not $roles[$i].JoinWritten -and $roles[$i - 1].Ready) {
                Write-Atomic (Join-Path $roles[$i].Repl 'join') ''
                $roles[$i].JoinWritten = $true
                Write-Host "[$($roles[$i].Role)] $($roles[$i - 1].Role) is READY - joining" -ForegroundColor DarkGray
            }
        }
        $stuck = @($roles | Where-Object { $_.OpenTest -and $now -gt $_.OpenUntil -and -not (Test-RoleExited $_) })
        if ($stuck.Count) {
            $script:stalled = $stuck[0].OpenTest
            Write-Host "[$($stuck[0].Role)] $($stuck[0].OpenTest) ran past its timeout + 60 s - STALLED" -ForegroundColor Red
            break
        }
        # The host outlives its peers, so a peer still running 90 s after it is stuck;
        # a peer that ended without DONE ok leaves the others 60 s.
        foreach ($r in $roles) {
            if ($r.ExitSeen -or -not (Test-RoleExited $r)) { continue }
            $r.ExitSeen = $true
            $grace = if ($r -eq $roles[0]) { 90 } elseif ($r.Progress -notmatch "\[xrr_test\]\[$($r.Role)\] DONE ok ") { 60 } else { 0 }
            if ($grace -and $now.AddSeconds($grace) -lt $deadline) { $deadline = $now.AddSeconds($grace) }
        }
        if ($now -gt $deadline) { break }
        Start-Sleep -Seconds 2
    }
    foreach ($r in $roles) {
        if (-not (Test-RoleExited $r)) {
            Write-Host "[$($r.Role)] still running at the deadline - killed" -ForegroundColor Red
            Stop-Role $r
            $r.Killed = $true
        }
    }
}
finally {
    foreach ($r in $roles) {
        if (($r.Proc -or $r.Started) -and -not (Test-RoleExited $r)) { Stop-Role $r; $r.Killed = $true }
        Remove-Item -LiteralPath (Join-Path $r.Install.Gamedata 'scripts\modxml_xrr_test.script') -Force -ErrorAction SilentlyContinue
        if ($r.Install.IsRemote -and (Test-RoleExited $r)) {
            Remove-Item -LiteralPath $r.RunDir -Recurse -Force -ErrorAction SilentlyContinue
            Get-ChildItem -LiteralPath $r.Agent -File -Filter "$(Split-Path $r.Job -Leaf).*" | Where-Object { $_.Extension -ne '.exited' } |
                Remove-Item -Force -ErrorAction SilentlyContinue
        }
    }
    if ($script:mo2Started -and -not $script:mo2Started.HasExited) { Stop-Process -Id $script:mo2Started.Id -Force }
}

$allOk = $true
foreach ($r in $roles) {
    $saved = Join-Path $outDir "$($r.Role).log"
    $log   = Get-RoleLog $r
    if ($log -and (Test-Path -LiteralPath $log)) { Copy-Item -LiteralPath $log -Destination $saved -Force }
    $lines = @(if (Test-Path -LiteralPath $saved) { Get-Content -LiteralPath $saved })

    Write-Host "`n== $($r.Role) ($saved)" -ForegroundColor Cyan
    $foreign = $null
    if ($r.Install.IsRemote) {
        # Attributed by the install path the log itself names, not the file it was found as.
        $tail = $r.Install.Root.Substring($r.Share.Length).TrimEnd('\')
        $named = $lines | ForEach-Object {
            if ($_ -match 'steam init context: cwd="(.+)\\bin"' -or $_ -match '^-----loading (.+)[/\\]bin[/\\]\.\.\\gamedata\\configs\\system\.ltx') { $Matches[1].Replace('/', '\') }
        } | Select-Object -First 1
        if (-not $named -or -not $named.EndsWith($tail, [StringComparison]::OrdinalIgnoreCase)) {
            $foreign = "log $log names install '$named', not ...$tail"
            Write-Host "  $foreign" -ForegroundColor Red
        }
    }
    $ours = @($lines | Where-Object { $_.Contains('[xrr_test][') })
    $ours | ForEach-Object {
        $color = if ($_ -cmatch '\] (FAIL|ERROR)') { 'Red' } elseif ($_ -cmatch '\] PASS') { 'Green' } else { 'Gray' }
        Write-Host "  $_" -ForegroundColor $color
    }
    $fatal = @($lines | Where-Object { $_ -cmatch 'FATAL ERROR' })
    $fatal | Select-Object -First 5 | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }
    $illegal = @($lines | Where-Object { $_ -cmatch '!\[xrRazom\]\[phase\] illegal edge' })
    if ($illegal.Count) { Write-Host "  $($illegal.Count) illegal phase edge(s)" -ForegroundColor Red }
    $illegal | Select-Object -First 5 | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }

    $ok = -not $r.Killed -and -not $foreign -and -not $fatal.Count -and -not $illegal.Count -and ($ours -cmatch "\[xrr_test\]\[$($r.Role)\] DONE ok ")
    # DONE ok precedes quit, so a crash in shutdown still follows it. Steam's crash
    # handler can end the process without xray's `at address` line or any exit trace.
    $closed  = [bool]($lines | Where-Object { $_.Contains('[xrLogger] InternalCloseLog called') })
    $code    = Get-RoleExitCode $r
    $crashed = $ok -and (-not $closed -or $code -ne 0)
    if ($crashed -or -not $ok) { $allOk = $false }
    $verdict = if ($crashed) {
        "CRASH at exit (log closed: $closed, exit code $(if ($null -eq $code) { 'unknown' } else { '0x{0:X8}' -f $code }))"
    } elseif ($ok) { 'PASS' } else { 'FAIL' }
    Write-Host "  => $verdict" -ForegroundColor $(if ($verdict -eq 'PASS') { 'Green' } else { 'Red' })
    if ($r.Install.IsRemote) { Remove-Item -LiteralPath "$($r.Job).exited" -Force -ErrorAction SilentlyContinue }
    $r.Lines = $ours
}

$relaunchFrom = $null
if ($suiteTests.Count) {
    $names = @($suiteTests | ForEach-Object { [IO.Path]::GetFileNameWithoutExtension($_) })
    foreach ($r in $roles) {
        $r.Verdicts = @{}
        $open = $null
        foreach ($line in $r.Lines) {
            if ($line -cmatch "\[xrr_test\]\[$($r.Role)\] (?:BEGIN|RESUME) (\S+)") { $open = $Matches[1] }
            elseif ($line -cmatch "\[xrr_test\]\[$($r.Role)\] END (\S+) (\w+)") { $r.Verdicts[$Matches[1]] = $Matches[2]; $open = $null }
        }
        if ($open) {
            $r.Verdicts[$open] = if ($script:stalled -eq $open) { 'STALLED' } elseif ($r.Killed) { 'KILLED' } else { 'CRASH' }
        }
    }
    Write-Host "`n== suite $Suite" -ForegroundColor Cyan
    Write-Host (('  {0,-36}' -f 'test') + (($roles | ForEach-Object { '{0,-10}' -f $_.Role }) -join ''))
    $lastRun = -1
    for ($i = 0; $i -lt $names.Count; $i++) {
        $row = @($roles | ForEach-Object { if ($_.Verdicts.ContainsKey($names[$i])) { $_.Verdicts[$names[$i]] } else { 'NOT RUN' } })
        $bad = @($row | Where-Object { $_ -notin 'ok', 'NOT RUN' }).Count
        $color = if ($bad) { 'Red' } elseif ($row -contains 'NOT RUN') { 'DarkGray' } else { 'Green' }
        Write-Host (('  {0,-36}' -f $names[$i]) + (($row | ForEach-Object { '{0,-10}' -f $_ }) -join '')) -ForegroundColor $color
        if (@($row | Where-Object { $_ -ne 'NOT RUN' }).Count) { $lastRun = $i }
        if ($bad) { $allOk = $false }
    }
    # Relaunched past the last test any role reached, so a relaunch cannot loop.
    if ($lastRun -ge 0 -and $lastRun + 1 -lt $names.Count) { $relaunchFrom = $names[$lastRun + 1] }
}

Write-Host "`nLogs: $outDir"
if ($relaunchFrom) {
    if ($NoRelaunch) {
        Write-Host "The launch ended early; the rest: .\test.ps1 -Suite $Suite$(if ($Launch) { " -Launch $Launch" }) -From $relaunchFrom" -ForegroundColor Yellow
        $allOk = $false
    } else {
        Write-Host "`nThe launch ended early - relaunching from $relaunchFrom" -ForegroundColor Yellow
        & $PSCommandPath -Suite $Suite -From $relaunchFrom @passOn
        if ($LASTEXITCODE -ne 0) { $allOk = $false }
    }
}
exit $(if ($allOk) { 0 } else { 1 })
