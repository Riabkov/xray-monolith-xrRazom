# FOMOD installer in the release zip

Status: implemented in `release.ps1` and `lib\xrr-fomod.ps1`. The Slim and
Full wizards were walked through in Mod Organizer 2 2.5.2. Other facts about MO2
come from reading its source; what was not checked is listed at the end.

## What it buys

A `fomod\` folder in the release zip makes MO2's "Install a new mod from an
archive" open a wizard instead of copying the archive as-is.

- **The MO2 mod is built for the user.** They no longer create `xrRazom Co-op`
  by hand and move `gamedata` + `db` into it; they pick the zip and click
  through.
- **Only the mod half is installed.** Without FOMOD, MO2 accepts our zip anyway
  (its Anomaly plugin treats any archive with `gamedata` or `db` at the root as
  valid) and copies everything, so `Anomaly\` with all eight exes would end up
  inside the mod as dead weight. FOMOD installs only the folders the config
  names.
- **Name, version, link.** MO2 reads `Name`, `Author`, `Version` and `Website`
  from `fomod\info.xml`: the mod is named `xrRazom Co-op` whatever the zip is
  called, the Version column shows the release, and "Visit on web" opens the
  ModDB page. `Id` is left out on purpose: it is a Nexus mod id.
- **Add-ons are choices.** MCM, FDDA and the UA translation are checkboxes. On
  G.A.M.M.A. this matters: the v1.3 Full Bundle dropped its own MCM into the
  top-priority mod, over the copy GAMMA ships.
- **Upgrades should get cleaner.** Because the name is fixed, installing a new
  version lands on the existing mod and MO2 asks whether to merge or replace;
  replacing would also clear the stale `00_modded_exes_gamedata.db0` the v1.3
  layout left in it. Not verified - see the end.

It is an established format here: 60 of the mods in the local GAMMA install were
packaged with a `fomod\ModuleConfig.xml`.

## What it cannot do

- **Install the engine.** FOMOD produces one MO2 mod and writes nowhere else.
  The exes and the companion gamedata still go into the real game folder by
  hand: the companion has to sit below every MO2 mod while the co-op gamedata
  sits above them all, and one mod cannot be in both places.
- **Enable the mod or set its priority.** "Tick it, then right-click -> Send
  to... -> Highest priority" stays a manual step.
- **Detect the install.** File conditions (`fileDependency`) only work for
  non-plugin files when MO2's `use_any_file` setting is on, and it defaults to
  off. So the wizard cannot see whether GAMMA or MCM is present; it asks.
- **Survive the GAMMA launcher.** An update still restores the stock exes and
  resets the mod list.
- **Help a direct install.** Without MO2 the `fomod\` folder is ignored.

Net effect on the MO2 flow: the "create a folder and move two folders into it"
step became a wizard and the F5 refresh went away. Copying `Anomaly\` and
giving the mod the highest priority remain.

## Archive layout

The root is a complete minimal install in both bundles. Optional mods sit in
`options\`, one tree each, because a FOMOD option needs its own source folder -
MCM is no longer merged into `gamedata\`.

```
Anomaly\bin\                    exes + networking runtime        (manual, game folder)
Anomaly\gamedata\               modded-exes companion            (manual, game folder)
gamedata\                       xrRazom over the xrMPE animations (required)
options\MCM\gamedata\                                            Full only
options\FDDA\db\mods\10_fdda_gamedata.db0                        Full only
options\UA localization\db\mods\11_ua_localization_gamedata.db0  Full only
options\GAMMA Grass Instancing\gamedata\                         both, GAMMA only
gamma\gamedata\                 Slim mods' GAMMA-only overlays    (G.A.M.M.A. answer)
fomod\info.xml
fomod\ModuleConfig.xml
```

xrMPE is loose inside `gamedata\`, not an archive: under MO2 an archive in
`db\mods` loses to every loose file whatever the mod's priority, so any other
mod's animations would override it. Loose in the highest-priority mod, it wins.

A direct install copies `Anomaly\`'s contents, then `gamedata`, then the
contents of whichever `options\<name>\` it wants.

## Wizard

1. **Engine files** - two unticked checkboxes, "I've copied the bin folder" and
   "I've copied the gamedata folder", each with a one-line description of what
   to copy and where.
2. **Engine files not copied** - shown only when a box on page 1 was left
   unticked: go back, or continue knowing co-op will not work yet.
3. **Your install** - Anomaly / G.A.M.M.A. Sets the `gamma` flag. On
   G.A.M.M.A. a `conditionalFileInstalls` pattern installs `gamma\gamedata`
   into `gamedata`; today that is xAGNA's GFY weapon-placement fix (its
   README says why it must not reach vanilla). The answer changes the config
   fingerprint, so a host and peer must answer alike.
4. **Add-ons** - checkboxes, ticked by default. On G.A.M.M.A. all three are
   not usable today: GAMMA ships its own MCM and FDDA, and the UA translation
   is not safe there yet.
5. **Grass on GAMMA** - shown only on a G.A.M.M.A. answer: one checkbox, ticked
   by default because GAMMA crashes without the grass shaders it leaves out (†).
   They must match the Atmospherics release GAMMA installs, so a GAMMA update can
   make the ticked box the cause of a crash; the folder's README has the pairing.
6. **Last step** - after the installer closes, enable the mod and send it to
   the highest priority (right-click -> Send to... -> Highest priority).

A Slim zip has only the grass option, so it skips page 4. Only Slim mods may
carry a `<Dir>\gamma\gamedata` overlay: the pattern keys on the GAMMA answer
alone, not on an option's checkbox.

Page 1 cannot hard-block. MO2 turns a must-select group with one option into a
ticked, greyed item, and pre-ticks the first option of one with several, so the
boxes are a free choice and page 2 is what makes leaving one empty visible. It
relies on an unset flag comparing equal to the empty string.

Every string is English plus Ukrainian: names as `English / Українською`,
descriptions as one short line per language - nobody reads a paragraph in an
installer. FOMOD has no localisation of its own.

Both XML files are generated by `New-XrrFomod`. The text lives in
`lib\xrr-fomod.strings.json`, add-on names and descriptions included, keyed by
the mod's `Dir`; a Full mod with no entry there fails the release. Which mods
are options, and which are switched off on GAMMA (`NoGamma`), still comes from
the mod table in `lib\xrr-common.ps1`.

## Decisions taken (2026-10-01)

1. xrMPE stays required. It changes the config fingerprint, so as a checkbox a
   mismatched pair could not connect. (2026-10-03: moved from a root `db\`
   archive to loose files in `gamedata\`.)
2. Slim stays. Both zips carry a FOMOD.
3. `build_gamma.ps1 -Zip` is a local-build artifact only and is unchanged;
   GAMMA players install from the release zip.
4. The optional add-ons ship as db0 even under MO2, where an archive in
   `db\mods` loses to every loose file regardless of mod order. Acceptable for
   FDDA and UA; not for xrMPE, hence the above.

## Not verified

- That MO2 runs `conditionalFileInstalls` on a `flagDependency` and puts
  `gamma\gamedata` in the mod on a G.A.M.M.A. answer, and not on Anomaly.

- That the warning page disappears after going back and ticking both boxes.
- What the installed mod folder holds after the wizard (expected: `gamedata`
  only, plus the ticked options' files).
- MO2's merge / replace prompt on reinstalling over an existing mod, and that
  replace removes files the new version no longer carries. From memory of the
  UI, not from source.
- That db0 archives inside an MO2 mod load. The v1.3 ModDB steps already relied
  on it; not tested here.
- Putting `bin\` in the mod. MO2's VFS does redirect the exe path when one
  hooked process starts another, so a launch through `AnomalyLauncher.exe` might
  pick up exes from a mod; MO2 starting `bin\AnomalyDX11AVX.exe` itself would
  not, and GAMMA's MO2 lists both launch routes. Not a basis for the design.

Read from source rather than assumed: a `SelectAll` group draws ticked and
disabled, `Recommended` pre-ticks, `NotUsable` unticks and disables, any install
step at all makes MO2 show the full wizard, and only the named folders reach the
installed mod.

Sources: `ModOrganizer2/modorganizer-installer_fomod` (`installerfomod.cpp`,
`fomodinstallerdialog.cpp`), `modorganizer-basic_games`
(`game_stalkeranomaly.py`), `usvfs` (`hooks/kernel32.cpp`).
