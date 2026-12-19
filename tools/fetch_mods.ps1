<#
.SYNOPSIS
    Fill "3rd party mods\<Dir>\" with each mod's payload.

.DESCRIPTION
    The payloads are other authors' work and are gitignored; each folder's tracked
    README.md says where they come from, and $packages below says what to take.
    GitHub packages are downloaded. ModDB serves files only to a browser, so
    download those by hand into one folder and pass it as -From: each package is
    found by name (a browser's "name (1).zip" copy counts), checked against the MD5
    recorded below and extracted. Without -From, the script lists what to download.

    A folder already holding gitignored files counts as present and is left alone;
    delete its payload to install it again. Files git tracks are never written.

    A mod still waiting for a download is not an error unless -Require names its folder.

.EXAMPLE
    .\tools\fetch_mods.ps1 -From $env:USERPROFILE\Downloads
#>
param(
    [string] $From,
    [string[]] $Require = @()
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Windows PowerShell's progress bar slows Invoke-WebRequest many times over
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
# Windows' own bsdtar reads zip, 7z and rar; a GNU tar earlier on PATH reads none of them.
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'

# One row per package. Parts maps a folder in the archive to one under "3rd party mods\<Dir>\",
# applied in order, so a later part overwrites an earlier one. Archive paths are relative to
# its content root: a lone top-level folder (not gamedata) is stepped into.
#   Md5   ModDB's listed hash (DevTools: of the copy we used; its page is gone)
#   Page  where to download it by hand; Get  a direct URL, for packages the script downloads itself
#   Skip  wildcards, relative to the mod folder, of files not to take
#   Optional  the mod installs without it, with a warning, unless -Require names the mod
$packages = @(
    @{ Dir = 'DevTools'; File = 'Anomaly_DevTools_v1.3.5.zip'; Md5 = 'b2ed20e88c844f6d2a4518b47581f136'
       Page = 'https://www.moddb.com/mods/anomaly-devtools (gone; no other source is known)'
       Parts = [ordered]@{ 'gamedata' = 'gamedata' } }
    @{ Dir = 'FDDA'; File = 'Food_drug_and_drinks_animations_v0.9b.7z'; Md5 = '11a421b3f6496aacb6f2d367a058c61f'
       Page = 'https://www.moddb.com/mods/stalker-anomaly/addons/food-drug-and-drinks-animations-reuploaded'
       Parts = [ordered]@{ 'gamedata' = 'gamedata' } }
    @{ Dir = 'MAS'; File = 'modular-attachment-system.14.zip'; Md5 = '41a38880f4378c10dcc7b90546f2f72a'
       Page = 'https://www.moddb.com/mods/stalker-anomaly/addons/modular-attachment-system'
       Parts = [ordered]@{
           '1. Main/gamedata'                            = 'gamedata'
           '3. Vanilla scopes (optional)/gamedata'       = 'gamedata'
           '4. Vanilla extra scopes (optional)/gamedata' = 'gamedata' } }
    @{ Dir = 'MCM'; File = 'Anomaly-Mod-Configuration-Menu-0e0484ba9.zip'
       Get = 'https://github.com/RAX-Anomaly/Anomaly-Mod-Configuration-Menu/archive/0e0484ba9636336abee8e89a79c2daece5249689.zip'
       Parts = [ordered]@{ 'gamedata' = 'gamedata' } }
    @{ Dir = 'UA localization'; File = 'Ukrainizator_Anomaly_v16-02-25.zip'; Md5 = '15535c94a5afc0bea8afeca6315fe91b'
       Page = 'https://www.moddb.com/mods/stalker-anomaly/addons/na245822'
       Parts = [ordered]@{ 'gamedata' = 'gamedata' }
       Skip = @('gamedata/configs/localization.ltx') }
    @{ Dir = 'UA localization'; File = 'anomaly_ukrainian-voices_1.2.2.7z'; Md5 = '3659d175b86e3bcc29ebbdb8f9685a4e'
       Page = 'https://www.moddb.com/mods/stalker-anomaly/addons/anomaly-ukrainian-voices'
       Parts = [ordered]@{ 'gamedata' = 'gamedata' }
       Skip = @('gamedata/configs/gameplay/character_desc_*.xml') }
    @{ Dir = 'UA localization'; File = 'xrr_ua_fixes.zip'; Md5 = '5063f77792f4e41fd793c5e6517504c6'; Optional = $true
       Page = 'the draft release "Mod Packages" (collaborators only)'
       Parts = [ordered]@{ 'gamedata' = 'gamedata' } }
    @{ Dir = 'xAGNA'; File = 'xAGNA-1e2242073.zip'
       Get = 'https://github.com/chemzs-stalker/xAGNA/archive/1e224207369ddfd5e156f42855ac506d6612c8a3.zip'
       Parts = [ordered]@{ 'gamedata' = 'gamedata' } }
)

function Test-Payload([string] $Name) {
    [bool](git -C $root ls-files --others --ignored --exclude-standard -- "3rd party mods/$Name/")
}

function Find-Package([hashtable] $Pkg) {
    if (-not $From) { return $null }
    $base = [IO.Path]::GetFileNameWithoutExtension($Pkg.File)
    $ext = [IO.Path]::GetExtension($Pkg.File)
    $candidates = @(Get-ChildItem -LiteralPath $From -File |
        Where-Object { $_.Name -eq $Pkg.File -or ($_.Name.StartsWith("$base (") -and $_.Extension -eq $ext) })
    foreach ($c in $candidates) {
        if ((Get-FileHash -LiteralPath $c.FullName -Algorithm MD5).Hash -eq $Pkg.Md5) { return $c.FullName }
    }
    if ($candidates) { Write-Warning "$($Pkg.File) in $From is not MD5 $($Pkg.Md5): a newer upload than this recipe?" }
    $null
}

function Get-ContentRoot([string] $Dir) {
    $items = @(Get-ChildItem -LiteralPath $Dir -Force)
    if ($items.Count -eq 1 -and $items[0].PSIsContainer -and $items[0].Name -ne 'gamedata') { return $items[0].FullName }
    $Dir
}

# Returns the packages still to download, or none once the mod is installed.
function Install-Mod([string] $Name, [string] $Rel, [hashtable[]] $Mine, [string] $Tmp) {
    $archives = @()
    $wanted = @()
    $skipped = @()
    foreach ($pkg in $Mine) {
        if ($pkg.ContainsKey('Get')) {
            New-Item -Path $Tmp -ItemType Directory -Force | Out-Null
            $path = Join-Path $Tmp $pkg.File
            Write-Host "$Name - downloading $($pkg.Get)" -ForegroundColor Cyan
            Invoke-WebRequest -UseBasicParsing -Uri $pkg.Get -OutFile $path
        } else {
            $path = Find-Package $pkg
        }
        if ($path) { $archives += @{ Pkg = $pkg; Path = $path } }
        elseif ($pkg.ContainsKey('Optional') -and $Name -notin $Require) { $skipped += $pkg }
        else { $wanted += $pkg }
    }
    if ($wanted) { return $wanted }
    foreach ($pkg in $skipped) { Write-Warning "$Name - installing without $($pkg.File), from $($pkg.Page)" }

    $tracked = New-Object 'Collections.Generic.HashSet[string]' ([StringComparer]::OrdinalIgnoreCase)
    git -C $root -c core.quotepath=off ls-files -- "$Rel/" | ForEach-Object { [void]$tracked.Add($_.Substring($Rel.Length + 1)) }

    # Collect every file first, so a package missing a part leaves the folder untouched.
    $files = [ordered]@{}
    $kept = 0
    foreach ($a in $archives) {
        $out = Join-Path $Tmp ([IO.Path]::GetFileNameWithoutExtension($a.Pkg.File))
        New-Item -Path $out -ItemType Directory -Force | Out-Null
        & $tar -xf $a.Path -C $out | Out-Null
        if ($LASTEXITCODE) { throw "$tar could not extract $($a.Path) (Windows 10's older tar may not read 7z)" }
        $content = Get-ContentRoot $out
        foreach ($part in $a.Pkg.Parts.GetEnumerator()) {
            $src = Join-Path $content $part.Key
            if (-not (Test-Path -LiteralPath $src -PathType Container)) {
                $top = (Get-ChildItem -LiteralPath $content -Force).Name -join ', '
                throw "$($a.Pkg.File) has no '$($part.Key)' folder (it holds: $top); the recipe needs updating"
            }
            $src = (Get-Item -LiteralPath $src).FullName
            foreach ($f in Get-ChildItem -LiteralPath $src -Recurse -File -Force) {
                $to = "$($part.Value)/" + $f.FullName.Substring($src.Length + 1).Replace('\', '/')
                if ($a.Pkg.ContainsKey('Skip') -and @($a.Pkg.Skip | Where-Object { $to -like $_ })) { continue }
                if ($tracked.Contains($to)) { $kept++; continue }
                $files[$to] = $f.FullName
            }
        }
    }

    $modDir = Join-Path $root $Rel
    foreach ($to in $files.Keys) {
        $dest = Join-Path $modDir $to
        [void][IO.Directory]::CreateDirectory((Split-Path $dest))
        [IO.File]::Copy($files[$to], $dest, $true)
    }
    if ($kept) { Write-Warning "$Name - left $kept files git tracks as they are" }
    if (-not $files.Count) { return }
    Write-Host "$Name - installed $($files.Count) files" -ForegroundColor Green
    $dests = @($Mine | ForEach-Object { $_.Parts.Values } | Sort-Object -Unique | ForEach-Object { "$Rel/$_" })
    if (git -C $root status --porcelain --untracked-files=all -- $dests) {
        Write-Warning "$Name - git status now lists files .gitignore does not cover"
    }
}

$present = 0; $failed = 0; $missing = @()
foreach ($readme in Get-ChildItem (Join-Path $root '3rd party mods\*\README.md') | Sort-Object FullName) {
    $name = $readme.Directory.Name
    $rel = "3rd party mods/$name"
    if (Test-Payload $name) {
        Write-Host "$name - present"
        $present++
        continue
    }
    $mine = @($packages | Where-Object { $_.Dir -eq $name })
    if (-not $mine) {
        Write-Host "$name - no package recipe; see its README"
        continue
    }
    $tmp = Join-Path ([IO.Path]::GetTempPath()) "xrr_fetch_mods_$PID"
    try {
        $missing += @(Install-Mod $name $rel $mine $tmp)
    }
    catch {
        Write-Warning "$name - $($_.Exception.Message)"
        $failed++
    }
    finally {
        if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force }
    }
}

if ($missing) {
    Write-Host ''
    Write-Host 'Download these in a browser (ModDB has no script access) into one folder:' -ForegroundColor Yellow
    foreach ($pkg in $missing) { Write-Host "  $($pkg.Dir): $($pkg.File)  from $($pkg.Page)" }
    Write-Host 'then run:  .\tools\fetch_mods.ps1 -From <that folder>' -ForegroundColor Yellow
}
Write-Host ''
Write-Host "$present present, $(@($missing | ForEach-Object { $_.Dir } | Sort-Object -Unique).Count) waiting for a download, $failed failed" -ForegroundColor Green
# Tracked scripts keep a mod's gamedata\ in place without its payload, so packing would not notice.
$absent = @($Require | Where-Object { -not (Test-Payload $_) })
if ($absent) { Write-Host "Required but not installed: $($absent -join ', ')" -ForegroundColor Red }
if ($failed -or $absent) { exit 1 }
