<#
    Driving MSBuild over the solution.

    Kept apart from packing and staging because it is the one step that depends
    on nothing else.
#>

function Get-XrrForceCleanTargets {
    <#
        The intermediate directories -Force empties for the given solution
        configurations, read from engine.sln: a project's intermediate folder is
        its project configuration, so Release-AVX\xrGame is shared by several
        solution configurations and ReleaseR4-AVX\xrEngine is DX11-AVX's alone.

        xrGame and xrRazom lose their objects; xrEngine loses the incremental
        LTCG state (.iobj/.ipdb), which only the LTCG configurations produce.
        Nothing is deleted here. A configuration the solution does not map for
        one of the three projects throws, so the clean can never fall short.
    #>
    param(
        [Parameter(Mandatory = $true)][object]   $Xrr,
        [Parameter(Mandatory = $true)][string[]] $Configs
    )

    $projects = [ordered]@{
        xrEngine = @{ Guid = '2578C6D8-660D-48AE-9322-7422F8664F06'; Patterns = @('*.iobj', '*.ipdb') }
        xrGame   = @{ Guid = '200652A6-043E-4634-8837-87983B3BD5E0'; Patterns = @('*.obj') }
        xrRazom  = @{ Guid = 'A7B3C4D5-E6F7-4890-ABCD-EF1234567890'; Patterns = @('*.obj') }
    }
    $slnLines = Get-Content -LiteralPath $Xrr.Sln

    $seen = @{}
    foreach ($cfg in $Configs) {
        foreach ($name in $projects.Keys) {
            $pattern = '^\s*\{' + $projects[$name].Guid + '\}\.' + [regex]::Escape($cfg) + '\|x64\.ActiveCfg = (.+)\|x64\s*$'
            $found = @($slnLines | ForEach-Object { [regex]::Match($_, $pattern, 'IgnoreCase') } | Where-Object { $_.Success })
            if ($found.Count -ne 1) { throw "engine.sln maps $cfg to no single $name configuration; cannot decide what -Force cleans." }

            $projectConfig = $found[0].Groups[1].Value
            $key = "$projectConfig\$name"
            if ($seen.ContainsKey($key)) { continue }
            $seen[$key] = $true
            [pscustomobject]@{
                Name     = $key
                Dir      = Join-Path $Xrr.Root "_build\intermediate\$key"
                Patterns = $projects[$name].Patterns
            }
        }
    }
}

function Invoke-XrrCompile {
    <#
        Build each configuration in turn and return the exes produced.

        -Force drops the xrGame/xrRazom objects and the exe's incremental LTCG
        state for the configurations being built, so the LTCG link regenerates
        code for every function. Other projects' objects are reused, and the
        Profiled and Verified configurations have no LTCG.

        The eight solution configurations map onto two project configurations -
        Release and Release-AVX - differing only in which renderer project builds,
        so a full sweep costs two real compiles plus renderer deltas rather than
        eight. They share intermediate directories accordingly, which is also why
        they cannot be built concurrently within one worktree.

        -BuildTag is appended to XRR_MOD_VERSION, and the host rejects a peer
        whose whole version differs. Unbound, it is -local.<commit>, so a local
        build never passes for a published one; a release passes ''.
    #>
    param(
        [Parameter(Mandatory = $true)][object]   $Xrr,
        [Parameter(Mandatory = $true)][string[]] $Configs,
        [string] $BuildTag,
        [switch] $Force
    )

    if (-not $PSBoundParameters.ContainsKey('BuildTag')) {
        # Cut by hand: --short lengthens a hash that is ambiguous in one clone, and two machines must agree.
        $head = & git -C $Xrr.Root rev-parse HEAD
        if ($LASTEXITCODE -ne 0) { throw "Not a git checkout: $($Xrr.Root)" }
        $BuildTag = "-local.$($head.Substring(0, 10))"
    }
    # Reaches the compiler as a string literal through an MSBuild property.
    if ($BuildTag -notmatch '^(-[0-9A-Za-z.]+)?$') { throw "Build tag '$BuildTag' must be empty or '-' followed by letters, digits and dots." }

    if (-not $Xrr.MSBuild) {
        throw "MSBuild not found. Install VS 2026 or its Build Tools (VCTools + MSVC v145 + Windows11SDK.26100), or set `$MSBuildPath in $($Xrr.LocalConfig)."
    }
    if (-not (Test-Path -LiteralPath $Xrr.Sln)) { throw "Solution not found: $($Xrr.Sln)" }
    if (-not (Test-Path -LiteralPath (Join-Path $Xrr.Root '3rd party\gns\include\steam\steam_api.h'))) {
        throw "Steamworks SDK not installed. Download it from https://partner.steamgames.com/downloads/list, then run .\tools\setup_steamworks.ps1 -Sdk <zip or folder>."
    }
    $slLib = Join-Path $Xrr.Root 'src\3rd party\streamline-sdk-v2.11.1\lib\x64\sl.interposer.lib'
    if (-not (Test-Path -LiteralPath $slLib) -or (Get-Item -LiteralPath $slLib).Length -lt 1024) {
        throw "Streamline import library missing or still an LFS pointer: $slLib"
    }

    foreach ($cfg in $Configs) {
        if (-not $XrrExeMap.Contains($cfg)) {
            throw "Unknown configuration '$cfg'. Known: $(($XrrExeMap.Keys) -join ', ')"
        }
    }

    if ($Force) {
        Write-Host "Force: dropping xrGame/xrRazom object files and the exe's incremental LTCG state ..." -ForegroundColor Yellow
        foreach ($target in Get-XrrForceCleanTargets -Xrr $Xrr -Configs $Configs) {
            if (-not (Test-Path -LiteralPath $target.Dir)) { continue }
            foreach ($pattern in $target.Patterns) {
                Get-ChildItem -LiteralPath $target.Dir -Filter $pattern -ErrorAction SilentlyContinue | Remove-Item -Force
            }
            Write-Host "  cleaned $($target.Name)" -ForegroundColor DarkYellow
        }
    }

    foreach ($cfg in $Configs) {
        Write-Host "`nBuilding $cfg (build tag '$BuildTag') ..." -ForegroundColor Cyan
        & $Xrr.MSBuild $Xrr.Sln /p:Configuration=$cfg /p:WindowsTargetPlatformVersion=10.0.26100.0 `
                       /p:PlatformToolset=v145 "/p:XrrBuildTag=$BuildTag" /m /v:m | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "MSBuild failed for $cfg (exit $LASTEXITCODE)" }

        $exe = Join-Path $Xrr.BuildOut $XrrExeMap[$cfg]
        if (-not (Test-Path -LiteralPath $exe)) { throw "$cfg reported success but produced no exe: $exe" }
    }

    return @($Configs | ForEach-Object { Join-Path $Xrr.BuildOut $XrrExeMap[$_] })
}
