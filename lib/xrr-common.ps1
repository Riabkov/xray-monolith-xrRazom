<#
    Shared foundation for the build and release orchestrators.

    Dot-source it, then call Initialize-XrrBuild with the repo root:

        . "$PSScriptRoot\lib\xrr-common.ps1"
        $xrr = Initialize-XrrBuild -Root $PSScriptRoot

    Everything downstream reads $xrr rather than re-deriving paths, so a rename
    lands in one place instead of failing later inside a second script.

    Scope: this file knows about the REPO and the TOOLCHAIN only. It has no
    knowledge of anyone's game installs - deploying to those is an optional layer
    (lib\xrr-deploy.ps1) driven entirely by build.local.ps1. A fresh clone can
    compile, pack and cut a release without configuring anything.
#>

# ── Third-party mods ─────────────────────────────────────────────────────────
# One row per mod, and the only place a mod is described. Adding one is a row,
# not edits scattered across two scripts.
#
#   Key     -Mod <key> on the command line, and the switch name in orchestrators
#   Dir     folder under "3rd party mods\"
#   Db      db/mods archive name; the NN_ prefix is load order (LocatorAPI sorts
#           alphabetically and last-registered wins). Empty = never packed: the
#           mod ships loose, merged into gamedata\ under xrRazom's own files. An
#           archive loses to every loose file, so under MO2 any other mod would
#           override it whatever its priority.
#   Bundle  Slim = in every release bundle, Full = only in Full-Bundle,
#           None = in no bundle by tier; only -Mod deploys it. The exception is
#           grass, which release.ps1 adds to both as a GAMMA-only option
#   Fingerprint  $true when the mod ships mod_system_*.ltx, which reaches the
#           merged pSettings the co-op config fingerprint hashes. Two bundles
#           that disagree on such a mod cannot connect - that is why xrMPE is
#           Slim rather than Full.
#   Mo2Name MO2 mod folder for the GAMMA environment; empty means the mod is not
#           offered there, because GAMMA already ships its own equivalent.
#   NoGamma $true = the release installer switches the option off for a player
#           who says they are on GAMMA: GAMMA ships its own (FDDA), or the mod is
#           not safe there yet (UA).
#
# A Bundle = 'Full' mod is a release-installer option, so it also needs its name
# and description in lib\xrr-fomod.strings.json, keyed by Dir.
$XrrMods = @(
    [pscustomobject]@{ Key = 'fdda';  Dir = 'FDDA';            Db = '10_fdda_gamedata.db0';            Bundle = 'Full'; Fingerprint = $false; Mo2Name = '';                         NoGamma = $true  }
    [pscustomobject]@{ Key = 'ua';    Dir = 'UA localization'; Db = '11_ua_localization_gamedata.db0'; Bundle = 'Full'; Fingerprint = $false; Mo2Name = 'xrRazom UA Localization';  NoGamma = $true  }
    [pscustomobject]@{ Key = 'xrmpe'; Dir = 'xAGNA';           Db = '';                                Bundle = 'Slim'; Fingerprint = $true;  Mo2Name = 'xrRazom xrMPE Animations'; NoGamma = $false }
    [pscustomobject]@{ Key = 'mas';   Dir = 'MAS';             Db = '20_mas_gamedata.db0';             Bundle = 'None'; Fingerprint = $true;  Mo2Name = 'xrRazom MAS';              NoGamma = $false }
    [pscustomobject]@{ Key = 'devtools'; Dir = 'DevTools';     Db = '30_devtools_gamedata.db0';        Bundle = 'None'; Fingerprint = $false; Mo2Name = 'xrRazom DevTools';         NoGamma = $false }
    [pscustomobject]@{ Key = 'grass';    Dir = 'GAMMA Grass Instancing'; Db = '';                    Bundle = 'None'; Fingerprint = $false; Mo2Name = 'xrRazom GAMMA Grass Instancing'; NoGamma = $false }
)

# The one MO2 entry an end user has to manage, and the pre-2026-07-19 entry that
# shipped the companion gamedata separately - removed on sight.
$XrrCoopModName     = 'xrRazom Co-op'
$XrrObsoleteModName = 'xrRazom Modded Exes Gamedata'

# MCM is not in the table: it deploys loose into gamedata\ rather than as a db0,
# and it decides which ui_main_menu.script the xrRazom menu patch attaches to.
$XrrMcmDir       = 'MCM'

# Archives older builds packed and that now ship loose (the companion, xrMPE);
# a deploy deletes them.
$XrrLegacyDb0 = @('00_modded_exes_gamedata.db0', '12_xrmpe_anims_gamedata.db0')

# Loose files, relative to gamedata\, that a bundled mod dropped; a deploy deletes
# them. Deploy prunes only scripts, and the xrMPE VOL1.2 configs would otherwise
# outrank xAGNA's in the merged pSettings and the config fingerprint.
$XrrLegacyLoose = @(
    'configs\mod_system_zzzzzzzzzzzzzz_xrmpe_chemzs_actor.ltx'
    'configs\mod_system_zzzzzzzzzzzzzz_xrmpe_chemzs_m_stalker.ltx'
    'configs\mod_system_zzzzzzzzzzzzzz_xrmpe_chemzs_wpn_pos.ltx'
)

# ── Build configurations ─────────────────────────────────────────────────────
# DX8/DX9/DX10/DX11 all map to the same project configuration (Release|x64) and
# differ only in which renderer project the solution builds, so the eight configs
# cost two real compiles - Release and Release-AVX - plus renderer deltas.
$XrrExeMap = [ordered]@{
    'DX8'          = 'AnomalyDX8.exe'
    'DX8-AVX'      = 'AnomalyDX8AVX.exe'
    'DX9'          = 'AnomalyDX9.exe'
    'DX9-AVX'      = 'AnomalyDX9AVX.exe'
    'DX10'         = 'AnomalyDX10.exe'
    'DX10-AVX'     = 'AnomalyDX10AVX.exe'
    'DX11'         = 'AnomalyDX11.exe'
    'DX11-AVX'     = 'AnomalyDX11AVX.exe'
    'Release'      = 'AnomalyDX11.exe'
    'Release-AVX'  = 'AnomalyDX11AVX.exe'
    'VerifiedDX11' = 'VerifiedDX11.exe'
    'ProfiledDX11' = 'AnomalyDX11.exe'
}
$XrrAllConfigs = @('DX8', 'DX8-AVX', 'DX9', 'DX9-AVX', 'DX10', 'DX10-AVX', 'DX11', 'DX11-AVX')

# The networking runtime every deployable needs beside the exes.
$XrrRuntimeFiles = @('steam_api64.dll', 'steam_appid.txt', 'GameNetworkingSockets.dll')

# Engine-bundled Streamline / DLSS runtime DLLs (src\lib\) required by DX11 exes.
$XrrEngineRuntimeFiles = @('sl.interposer.dll', 'sl.common.dll', 'sl.dlss.dll', 'sl.pcl.dll', 'sl.reflex.dll', 'nvngx_dlss.dll')

# ── Configuration ────────────────────────────────────────────────────────────

function Initialize-XrrBuild {
    <#
        Resolve the repo and toolchain paths once and return them as one object.

        Every default here is either derived from $Root or discovered on the
        machine, so this works on a fresh clone with no configuration. Anything
        machine-specific - other checkouts, relocated bulk inputs, and the deploy
        targets consumed by lib\xrr-deploy.ps1 - comes from build.local.ps1
        (gitignored; see build.local.example.ps1 for the shape).
    #>
    param(
        [Parameter(Mandatory = $true)][string] $Root,
        [switch] $Quiet
    )

    $MSBuildPath = ''            # pin an MSBuild.exe; empty = auto-discover

    # Bulk gitignored build inputs. A second worktree points these back at the
    # main checkout instead of duplicating ~1 GB, so they must stay overridable.
    $ThirdPartyMods = Join-Path $Root '3rd party mods'
    $XrrBinDir      = Join-Path $Root 'xrRazom\bin'

    # Packed db0s are content-cached and shared by every worktree, so the cache
    # belongs to the main checkout, not to whoever happens to be building.
    $Db0Cache = Join-Path $Root '_build\_db'

    # Deploy targets are opt-in and empty unless build.local.ps1 declares them.
    # No install path is guessed: the base has no business knowing where anyone
    # keeps their game. GAMMA environments follow the same rule and the same
    # shape - a list, so a second machine is a row rather than its own switch.
    $XrrDeployTargets = @()
    $XrrGammaEnvs     = @()
    $XrrGammaPeerRoot = ''
    $XrrGammaProfile  = 'G.A.M.M.A'

    $LocalConfig = Join-Path $Root 'build.local.ps1'
    if (Test-Path -LiteralPath $LocalConfig) {
        . $LocalConfig
        if (-not $Quiet) { Write-Host "Machine config: $LocalConfig" -ForegroundColor DarkGray }
    }

    return [pscustomobject]@{
        Root           = $Root
        LocalConfig    = $LocalConfig
        Sln            = Join-Path $Root 'src\engine.sln'
        BuildOut       = Join-Path $Root '_build\_game\bin_dbg'
        Compressor     = Join-Path $Root 'compressor'
        EngineGamedata   = Join-Path $Root 'gamedata'
        EngineRuntimeDir = Join-Path $Root 'src\lib'
        XrrGamedata    = Join-Path $Root 'xrRazom\gamedata'
        ThirdPartyMods = $ThirdPartyMods
        XrrBinDir      = $XrrBinDir
        Db0Cache       = $Db0Cache
        DeployTargets  = @($XrrDeployTargets)
        GammaEnvs      = @($XrrGammaEnvs)
        GammaPeerRoot  = $XrrGammaPeerRoot
        GammaProfile   = $XrrGammaProfile
        MSBuild        = (Resolve-XrrMSBuild -Pinned $MSBuildPath -LocalConfig $LocalConfig)
    }
}

function Get-XrrMod {
    <# Look a mod row up by Key, with the source gamedata path resolved. #>
    param(
        [Parameter(Mandatory = $true)][string] $Key,
        [Parameter(Mandatory = $true)][object] $Xrr
    )
    $mod = $XrrMods | Where-Object { $_.Key -eq $Key }
    if (-not $mod) { throw "Unknown mod '$Key'. Known: $(($XrrMods.Key) -join ', ')" }
    # <Dir>\gamma\gamedata, when present, overlays the mod on GAMMA installs only.
    $gamma = Join-Path $Xrr.ThirdPartyMods "$($mod.Dir)\gamma\gamedata"
    return [pscustomobject]@{
        Key         = $mod.Key
        Dir         = $mod.Dir
        Db          = $mod.Db
        Bundle      = $mod.Bundle
        Fingerprint = $mod.Fingerprint
        Mo2Name     = $mod.Mo2Name
        NoGamma     = $mod.NoGamma
        Gamedata    = (Join-Path $Xrr.ThirdPartyMods "$($mod.Dir)\gamedata")
        Gamma       = $(if (Test-Path -LiteralPath $gamma) { $gamma } else { '' })
    }
}

# ── Toolchain ────────────────────────────────────────────────────────────────

function Resolve-XrrMSBuild {
    <#
        amd64 MSBuild preferred: the 32-bit host's clr.dll AVs on vcxproj
        evaluation on the primary dev machine. The compiler toolchain itself is
        picked by the project, not by the MSBuild process.
    #>
    param([string] $Pinned, [string] $LocalConfig)

    if ($Pinned) {
        if (-not (Test-Path -LiteralPath $Pinned)) {
            throw "MSBuildPath from $LocalConfig does not exist: $Pinned"
        }
        return $Pinned
    }
    # vswhere is the only discovery that survives a non-default install path or a
    # different VS edition; it always sits under Program Files (x86). Pinned to
    # VS 2026: a VS 2022 MSBuild has no v145 (MSB8020).
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        foreach ($leaf in @('MSBuild\**\Bin\amd64\MSBuild.exe', 'MSBuild\**\Bin\MSBuild.exe')) {
            $found = @(& $vswhere -latest -products '*' -version '[18.0,19.0)' -requires Microsoft.Component.MSBuild -find $leaf)
            if ($found.Count) { return $found[0] }
        }
    }
    foreach ($p in @(
        'C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe',
        'C:\Program Files\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe',
        'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe')) {
        if (Test-Path $p) { return $p }
    }
    return ''
}

# ── Utilities ────────────────────────────────────────────────────────────────

function Copy-XrrBuiltExe {
    <#
        Copy one configuration's exe out of the build tree. The profiled build
        also gets its .pdb beside the exe: an Optick sampling capture needs the
        symbols in place. Every Release config emits a pdb too, but at ~270 MB
        each they stay in the build tree (cdb can be pointed there), or every
        deploy would push them to every install, SMB targets included; zips
        skip them regardless (New-XrrZip).
    #>
    param(
        [Parameter(Mandatory = $true)][object] $Xrr,
        [Parameter(Mandatory = $true)][string] $Config,
        [Parameter(Mandatory = $true)][string] $DestDir
    )
    $exe = $XrrExeMap[$Config]
    $src = Join-Path $Xrr.BuildOut $exe
    if (-not (Test-Path -LiteralPath $src)) { throw "$Config was not built: $src" }
    Copy-Item $src (Join-Path $DestDir $exe) -Force
    if ($Config -eq 'ProfiledDX11') {
        $pdb = [System.IO.Path]::ChangeExtension($src, '.pdb')
        if (Test-Path -LiteralPath $pdb) { Copy-Item $pdb $DestDir -Force }
    }
}

function Copy-XrrEngineRuntime {
    <#
        Copy the Streamline / DLSS runtime DLLs (src\lib\) beside the exes.
        sl.interposer.lib is hard-linked into DX11 builds, so non-GAMMA installs
        cannot start DX11 without these DLLs in Anomaly\bin\.
    #>
    param(
        [Parameter(Mandatory = $true)][object] $Xrr,
        [Parameter(Mandatory = $true)][string] $DestDir
    )
    foreach ($f in $XrrEngineRuntimeFiles) {
        $src = Join-Path $Xrr.EngineRuntimeDir $f
        if (-not (Test-Path -LiteralPath $src)) { throw "Engine runtime missing from $($Xrr.EngineRuntimeDir): $f" }
        Copy-Item $src $DestDir -Force
    }
}

function Copy-XrrLicenses {
    <#
        Put the engine license, xrRazom's NOTICE and the license of every library
        linked into the shipped DLLs in <DestDir>\licenses\. A subfolder, so a
        deploy (which copies bin's files only) leaves test installs alone.
    #>
    param(
        [Parameter(Mandatory = $true)][object] $Xrr,
        [Parameter(Mandatory = $true)][string] $DestDir
    )
    $dir = Join-Path $DestDir 'licenses'
    New-Item -Path $dir -ItemType Directory -Force | Out-Null
    Copy-Item (Join-Path $Xrr.Root 'License.txt'), (Join-Path $Xrr.Root 'NOTICE.txt') $dir -Force
    Copy-Item (Join-Path $Xrr.Root '3rd party\licenses\*.txt') $dir -Force
}

function New-XrrZip {
    <#
        Forward-slash entry names: some extractors mangle backslash separators.
        *.pdb is left out: a profiled stage carries the symbols beside its exe
        for installs, and they are a few hundred MB nobody downloading a build wants.
    #>
    param(
        [Parameter(Mandatory = $true)][string] $SourceDir,
        [Parameter(Mandatory = $true)][string] $ZipPath
    )
    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    if (Test-Path $ZipPath) { Remove-Item $ZipPath -Force }
    $root = (Resolve-Path $SourceDir).Path.TrimEnd('\') + '\'
    $zip  = [System.IO.Compression.ZipFile]::Open($ZipPath, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($f in Get-ChildItem -LiteralPath $SourceDir -Recurse -File -Force) {
            if ($f.Extension -eq '.pdb') { continue }
            $rel = $f.FullName.Substring($root.Length).Replace('\', '/')
            [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zip, $f.FullName, $rel, [System.IO.Compression.CompressionLevel]::Optimal) | Out-Null
        }
    } finally { $zip.Dispose() }
}

function Copy-XrrRobocopy {
    <#
        robocopy for bulk tree copies - orders of magnitude faster than Copy-Item
        over thousands of files, and the only thing that mirrors cheaply.

        Exit codes below 8 are success (1 = files copied, 2 = extra files present,
        3 = both); 8 and up are real failures. The caller must not let robocopy's
        code leak out as the script's own.
    #>
    param(
        [Parameter(Mandatory = $true)][string]   $Source,
        [Parameter(Mandatory = $true)][string]   $Dest,
        [Parameter(Mandatory = $true)][string]   $What,
        [string[]] $ExtraArgs = @('/E')
    )
    & robocopy $Source $Dest @ExtraArgs /NJH /NJS /NDL /NFL /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy failed ($What): exit $LASTEXITCODE" }
    $global:LASTEXITCODE = 0
}

function Get-XrrFlatGamedata {
    <#
        xrRazom's gamedata as it ships: every scripts\<folder>\*.script hoisted into
        scripts\. The engine finds a script by bare name, so the repo's script
        folders (mod_patches\) are source organisation only; deploys, zips and the
        MO2 mod all read this mirror instead of $Xrr.XrrGamedata.
    #>
    param([Parameter(Mandatory = $true)][object] $Xrr)

    $flat    = Join-Path $Xrr.Root '_build\_xrr_gamedata'
    $scripts = Join-Path $Xrr.XrrGamedata 'scripts'
    $folders = @(Get-ChildItem -LiteralPath $scripts -Directory)

    Copy-XrrRobocopy -Source $Xrr.XrrGamedata -Dest $flat -What 'flat xrRazom gamedata' `
                     -ExtraArgs (@('/MIR', '/XD') + @($folders | ForEach-Object { $_.FullName }))

    $taken = @{}
    foreach ($f in Get-ChildItem -LiteralPath $scripts -File) { $taken[$f.Name] = $f.FullName }
    foreach ($f in $folders | ForEach-Object { Get-ChildItem -LiteralPath $_.FullName -Recurse -File }) {
        if ($taken.ContainsKey($f.Name)) {
            throw "Script name clash after flattening: $($f.FullName) vs $($taken[$f.Name])"
        }
        $taken[$f.Name] = $f.FullName
        Copy-Item -LiteralPath $f.FullName -Destination (Join-Path $flat 'scripts') -Force
    }
    return $flat
}
