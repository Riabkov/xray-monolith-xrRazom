# GAMMA grass instancing shaders

A temporary, optional override for G.A.M.M.A. The engine draws DX11 grass with
instancing since Modded Exes 2026.12.19, and GAMMA installs Screen Space Shaders
24 and Atmospherics 2.69 without their grass-instancing folders, so the grass
vertex shaders fail to compile (`error X3018: invalid subscript 'tc'`).

## Source

All 15 files in `gamedata/` are unmodified copies from `Atmospherics_2.69_hotfix_1_SSS24.7z`
by **Hippobot**, folder `Feature Grass Instancing Support - Hashed Alpha`. They
replace the 5 files of `EX - Grass Instancing` in **Ascii1457**'s Screen Space
Shaders 24, which are the same in Hotfix 1 and Hotfix 2.

## The version must match GAMMA's Atmospherics

These files share headers with the rest of Atmospherics, so they compile only
over the release they came from:

| GAMMA has | Files from 2.69 | Files from 2.69 hotfix 1 |
|---|---|---|
| 2.69 | compile | fail: `atmos_pflora_v2.h` not found |
| 2.69 hotfix 1 | fail: `ATMOS_GRASS_HEMI_SCALE` undeclared | compile |

When GAMMA moves to another Atmospherics release, copy that release's folder here.
`mods_to_check.txt` in `.Grok's Modpack Installer` names the archive GAMMA
installs. Once GAMMA selects the grass folder itself, delete this one.

## Deployment

- **Release installer:** loose files under `options\GAMMA Grass Instancing\` in
  both bundles, offered on a page only the G.A.M.M.A. answer shows.
- **Dev GAMMA environment:** `.\build_gamma.ps1 -Mod grass`.

The files are tracked in git, like `xAGNA/gamma/`, because they are small plain
text and CI then needs no extra download.
