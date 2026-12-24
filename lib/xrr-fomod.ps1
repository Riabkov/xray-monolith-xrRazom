<#
    The FOMOD installer a release or build.ps1 -Zip archive carries for Mod
    Organizer 2.

    MO2 builds exactly one mod from it: the root gamedata\ (and db\, when the
    bundle has one) always, plus whichever options\<Name>\ trees the user ticks. It cannot write to the game
    folder or set mod order, so the wizard asks the user to confirm the first
    and tells them the second. Requires lib\xrr-common.ps1.

    Every text the wizard shows lives in xrr-fomod.strings.json, English and
    Ukrainian - a data file because Windows PowerShell reads a BOM-less script
    as ANSI and would mangle Cyrillic literals.
#>

$XrrModPage      = 'https://www.moddb.com/mods/xrrazom-stalker-anomaly-co-op'
$XrrFomodStrings = Join-Path $PSScriptRoot 'xrr-fomod.strings.json'

function Get-XrrFomodLabel {
    <# Both languages of one string, XML-escaped; the Ukrainian half is optional. #>
    param([Parameter(Mandatory = $true)][object] $Text, [Parameter(Mandatory = $true)][string] $Separator)
    $s = if ($Text.uk) { "$($Text.en)$Separator$($Text.uk)" } else { $Text.en }
    return [System.Security.SecurityElement]::Escape($s)
}

function Get-XrrFomodPlugin {
    param([Parameter(Mandatory = $true)][object] $Item, [Parameter(Mandatory = $true)][string[]] $Inner)
    return @(
        "            <plugin name=`"$(Get-XrrFomodLabel $Item.name ' / ')`">"
        "              <description>$(Get-XrrFomodLabel $Item.text "`n`n")</description>"
        $Inner | ForEach-Object { "              $_" }
        '            </plugin>')
}

function Get-XrrFomodStep {
    param(
        [Parameter(Mandatory = $true)][object]   $Page,
        [Parameter(Mandatory = $true)][string]   $GroupType,
        [Parameter(Mandatory = $true)][string[]] $Plugins,
        [string[]] $Visible = @()
    )
    return @(
        "    <installStep name=`"$(Get-XrrFomodLabel $Page.step ' / ')`">"
        $Visible | ForEach-Object { "      $_" }
        '      <optionalFileGroups order="Explicit">'
        "        <group name=`"$(Get-XrrFomodLabel $Page.group ' / ')`" type=`"$GroupType`">"
        '          <plugins order="Explicit">'
        $Plugins
        '          </plugins>'
        '        </group>'
        '      </optionalFileGroups>'
        '    </installStep>')
}

function New-XrrFomod {
    <#
        Write fomod\info.xml and fomod\ModuleConfig.xml into a staged tree.

        Options are the objects New-XrrStage laid out under options\, each also
        carrying NoGamma; their names and descriptions come from the strings
        file, keyed by Name. GammaOnly ones get a page only the GAMMA answer
        shows; a page with no options is left out.

        The engine page cannot force its boxes: MO2 pre-ticks one option of any
        must-select group. Leaving one unticked shows a warning page instead,
        which is as close to an acknowledgement as the format gets.

        GAMMA is a question to the user because MO2 cannot answer it: its file
        conditions ignore non-plugin files unless a setting is changed. The
        answer switches off the options marked NoGamma and installs the stage's
        gamma\gamedata, so the question is asked whenever either exists.
    #>
    param(
        [Parameter(Mandatory = $true)][string] $Stage,
        [Parameter(Mandatory = $true)][string] $Version,
        [object[]] $Options = @()
    )

    $s = [System.IO.File]::ReadAllText($XrrFomodStrings, [System.Text.Encoding]::UTF8) | ConvertFrom-Json
    $name = [System.Security.SecurityElement]::Escape($XrrCoopModName)

    $flag     = { param($n, $v) "<conditionFlags><flag name=`"$n`">$v</flag></conditionFlags>" }
    $type     = { param($t) "<typeDescriptor><type name=`"$t`"/></typeDescriptor>" }

    # MO2 shows one description at a time - the highlighted option's - so both
    # boxes carry the same text and the page reads whole either way.
    $bin      = [pscustomobject]@{ name = $s.engine.bin;      text = $s.engine.text }
    $gamedata = [pscustomobject]@{ name = $s.engine.gamedata; text = $s.engine.text }

    $steps = @()
    $steps += Get-XrrFomodStep -Page $s.engine -GroupType 'SelectAny' -Plugins @(
        Get-XrrFomodPlugin -Item $bin      -Inner @((& $flag 'bin_copied' 'On'),      (& $type 'Optional'))
        Get-XrrFomodPlugin -Item $gamedata -Inner @((& $flag 'gamedata_copied' 'On'), (& $type 'Optional')))

    # A flag no ticked option set compares equal to the empty string.
    $steps += Get-XrrFomodStep -Page $s.missing -GroupType 'SelectAll' -Visible @(
        '<visible operator="Or">'
        '  <flagDependency flag="bin_copied" value=""/>'
        '  <flagDependency flag="gamedata_copied" value=""/>'
        '</visible>') -Plugins @(
        Get-XrrFomodPlugin -Item $s.missing.item -Inner @((& $flag 'engine_missing' 'On'), (& $type 'Required')))

    $hasGamma = Test-Path -LiteralPath (Join-Path $Stage 'gamma\gamedata')
    if ($Options.Count -or $hasGamma) {
        $steps += Get-XrrFomodStep -Page $s.install -GroupType 'SelectExactlyOne' -Plugins @(
            Get-XrrFomodPlugin -Item $s.install.anomaly -Inner @((& $flag 'gamma' 'Off'), (& $type 'Recommended'))
            Get-XrrFomodPlugin -Item $s.install.gamma   -Inner @((& $flag 'gamma' 'On'),  (& $type 'Optional')))
    }

    $regularOptions = @($Options | Where-Object { -not ($_.PSObject.Properties['GammaOnly'] -and $_.GammaOnly) })
    $gammaOptions   = @($Options | Where-Object { $_.PSObject.Properties['GammaOnly'] -and $_.GammaOnly })

    if ($regularOptions.Count) {
        $plugins = foreach ($o in $regularOptions) {
            $item = $s.addons.options.PSObject.Properties[$o.Name]
            if (-not $item) { throw "No installer text for option '$($o.Name)' in $XrrFomodStrings" }
            $sub   = if ($o.Gamedata) { 'gamedata' } else { 'db' }
            $inner = @(
                '<files>'
                "  <folder source=`"options\$([System.Security.SecurityElement]::Escape($o.Name))\$sub`" destination=`"$sub`"/>"
                '</files>')
            if ($o.NoGamma) {
                $inner += @(
                    '<typeDescriptor>'
                    '  <dependencyType>'
                    '    <defaultType name="Recommended"/>'
                    '    <patterns>'
                    '      <pattern>'
                    '        <dependencies><flagDependency flag="gamma" value="On"/></dependencies>'
                    '        <type name="NotUsable"/>'
                    '      </pattern>'
                    '    </patterns>'
                    '  </dependencyType>'
                    '</typeDescriptor>')
            } else {
                $inner += (& $type 'Recommended')
            }
            Get-XrrFomodPlugin -Item $item.Value -Inner $inner
        }
        $steps += Get-XrrFomodStep -Page $s.addons -GroupType 'SelectAny' -Plugins @($plugins)
    }

    if ($gammaOptions.Count) {
        $plugins = foreach ($o in $gammaOptions) {
            $item = $s.addons.options.PSObject.Properties[$o.Name]
            if (-not $item) { throw "No installer text for option '$($o.Name)' in $XrrFomodStrings" }
            $sub   = if ($o.Gamedata) { 'gamedata' } else { 'db' }
            $inner = @(
                '<files>'
                "  <folder source=`"options\$([System.Security.SecurityElement]::Escape($o.Name))\$sub`" destination=`"$sub`"/>"
                '</files>'
                (& $type 'Recommended'))
            Get-XrrFomodPlugin -Item $item.Value -Inner $inner
        }
        $steps += Get-XrrFomodStep -Page $s.gamma_addons -GroupType 'SelectAny' -Visible @(
            '<visible>'
            '  <flagDependency flag="gamma" value="On"/>'
            '</visible>') -Plugins @($plugins)
    }

    $steps += Get-XrrFomodStep -Page $s.finish -GroupType 'SelectAll' -Plugins @(
        Get-XrrFomodPlugin -Item $s.finish.item -Inner @((& $flag 'finish' 'On'), (& $type 'Required')))

    # Read off the tree: the root has no db\ unless a required mod is packed,
    # and MO2 reports a named folder that is missing.
    $required = @('gamedata', 'db') | Where-Object { Test-Path -LiteralPath (Join-Path $Stage $_) } |
        ForEach-Object { "    <folder source=`"$_`" destination=`"$_`"/>" }

    $config = @(
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<config xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance" xsi:noNamespaceSchemaLocation="http://qconsulting.ca/fo3/ModConfig5.0.xsd">'
        "  <moduleName>$name</moduleName>"
        '  <requiredInstallFiles>'
        $required
        '  </requiredInstallFiles>'
        '  <installSteps order="Explicit">'
        $steps
        '  </installSteps>'
        $(if ($hasGamma) { @(
            '  <conditionalFileInstalls>'
            '    <patterns>'
            '      <pattern>'
            '        <dependencies><flagDependency flag="gamma" value="On"/></dependencies>'
            '        <files><folder source="gamma\gamedata" destination="gamedata"/></files>'
            '      </pattern>'
            '    </patterns>'
            '  </conditionalFileInstalls>') })
        '</config>')

    $info = @(
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<fomod>'
        "  <Name>$name</Name>"
        '  <Author>Harbingerr</Author>'
        "  <Version>$([System.Security.SecurityElement]::Escape($Version))</Version>"
        "  <Website>$XrrModPage</Website>"
        '</fomod>')

    $dir = Join-Path $Stage 'fomod'
    New-Item -Path $dir -ItemType Directory -Force | Out-Null
    $utf8 = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText((Join-Path $dir 'info.xml'), (($info -join "`r`n") + "`r`n"), $utf8)
    [System.IO.File]::WriteAllText((Join-Path $dir 'ModuleConfig.xml'), (($config -join "`r`n") + "`r`n"), $utf8)
}
