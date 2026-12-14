# xAGNA — STALKER Anomaly GAMMA NPC Animations Overhaul 1.05

Third-party mod by **Chemzs**: the xrMPE-derived third-person actor + NPC
animation set for Anomaly / GAMMA. It replaces
`../xrMPE Animations (Anomaly-GAMMA VOL1.2)`, the same author's older package,
and ships in every release bundle (`$XrrMods` key `xrmpe`, Slim).

- **Source:** https://github.com/chemzs-stalker/xAGNA, pinned to commit
  `1e22420`, whose `gamedata/` matched, file for file, the payload installed
  from the ModDB `xAGNA_1.05.zip`.
  The repo's `1.05-snapshot` release is an older commit (`xagna_core.script`
  differs). ModDB page:
  https://www.moddb.com/mods/stalker-anomaly/addons/xagna
- **Package:** `gamedata/` here is the repo's `gamedata/`.
- **Licensing:** the xrMPE team permitted xrRazom to use their animations; this
  is the Anomaly-targeted redistributable of that work.

## Payload is not tracked in git

The ~136 MB payload is gitignored, like FDDA; only this README is tracked.
`tools\fetch_mods.ps1` downloads it from the pinned commit. The payload is used
**unmodified**.

## GAMMA overlay (`gamma/`, tracked)

`gamma/gamedata/configs/mod_system_zzzzzzzzzzzzzzzzzz_gfy_v2_world_position_fixes.ltx`
is a community fix shared in the xAGNA Discord ("GFY v2"): third-person hold
and strap offsets tuned for xAGNA's clips on GAMMA's weapon models, for 420
weapon sections. It is not part of `xAGNA_1.05.zip`, so it is tracked here.

It must never reach a vanilla install: 173 of its sections are base Anomaly
weapons that `_base_anomaly_wpn_pos.ltx` already tunes for vanilla models, and
its name sorts after that file, so it would win. It also outranks GAMMA's own
`*_gamma_world_position_fixes.ltx` (3DSS, Frosty's NPC Weapons Reposition),
which is the point. A mod's `gamma/gamedata` is staged only for GAMMA: the
release FOMOD installs it when the player answers G.A.M.M.A., and
`build_gamma.ps1` overlays it on the mod's MO2 entry. It changes the config
fingerprint, so every player in a session must give the installer the same
answer.

`gamma/gamedata/meshes/actors/modded_stalker_animations/xrr_dorn_prone.omf`
holds one clip, `dorn_prone`, extracted unchanged from GAMMA's "Prone Fix -
Dorns" `stalker_smart_cover_animation.omf` by
`xRazom-anims/build_dorn_prone_omf.py`. xAGNA's bank of the same name shadows
Prone Fix's, and Prone Fix's `play_cycle("dorn_prone")` on a missing motion is
a FATAL; this folder loads next to every bank, so the clip is back whichever
bank wins. Rebuild it when Prone Fix updates the clip.

Local edit over the Discord copy: 3DSS's world-position fixes move many rifles
to `animation_slot = 8`, xAGNA's SMG hold. GFY moves them back to 2 but missed
`wpn_ace52` and `wpn_ak5c_bas_5c_tik`. Their rows here add `animation_slot = 2`
and take `position`/`orientation` from the GFY row of the section on the same
model (`wpn_ace21`, `wpn_ak5c_isg`). The
`wpn_saiga12s`, `_m1`, `_m2` and `wpn_vepr` rows were tuned for other meshes
(all but `_m2` fit the optional "[GRYF] Saiga Remodel") and float the gun on
stock GAMMA's `wpn_saiga12s.ogf`, whose origin matches vanilla. They now hold
that mesh by the GFY `wpn_akms_alt` row, with xAGNA's base Saiga `fire_point`.
An install that enables the GRYF remodel holds the Saiga too low with these
rows.

The 38 rows at the end of the file, under the "xrRazom rows" comment, are
generated, not hand-tuned. They cover GAMMA weapons that no GFY row reaches,
with two kinds of rows, and each row's comment names its source:
- a copy of the GFY row of a section that uses the same world model;
- a prediction from aligning the gun's side silhouette against GFY-tuned guns
  of the same `animation_slot`, kept only when the match is close.

Guns with no close match keep their current values. The generator lives
outside the repo. Re-apply the local edits and regenerate these rows when
refreshing the file.

## What changed from VOL1.2

1.05 is no longer only animation data.

- **Scripts** (`xagna_*.script`, `zzz_xagna_overrides.script`): a GOAP scheme
  in which idle NPCs pull out a PDA, a `state_mgr.set_state` wrap that turns
  greetings (`talk_default` / `choose`) into beckon/PDA variants, a stand-up
  exit from `xr_wounded.eat_medkit`, and MCM sliders for those chances. All of
  this lives in NPC logic, which never runs on a peer's mirrors (the
  `CScriptBinder::shedule_Update` cut); the host plays it, and the PDA prop
  reaches the peer through the existing attach sync. The `on_game_start` table
  edits run on both machines and do nothing on the peer.
  `npc_relaxed_idle_mode 0` is our engine's default already.
- **Configs:** `_m_stalker.ltx` (NPC step/speed), `_base_anomaly_wpn_pos.ltx`
  (third-person hold for 245 base weapons, `wpn_rpg7` included),
  `_items_pos.ltx` (the PDA prop). VOL1.2's `_actor.ltx` (player movement) is
  gone. All of them reach the config fingerprint, and the three VOL1.2 configs
  are deleted on deploy (`$XrrLegacyLoose`), since they would outrank these.
- **Banks:** `stalker_animation.omf` is now byte-identical to
  `stalker_animation_new.omf`, and so are the two `tolstyak` banks. New:
  `barman`, `tolstyak`, `ucheniy`. A PDA model and texture.
  The bone partitions are the same as VOL1.2's and our proxy OMF's (only the
  listing order differs). The partition table comes from the first-loaded bank,
  so our `modded_stalker_animations/*.omf` still blend correctly.

## Our earlier fixes against VOL1.2

- **RPG-7 held at chest height** (VOL1.2: 58 slot-4 torso clips grafted back
  to vanilla by `xRazom-anims/patch_xrmpe_rpg_slot4.py`). **Not re-applied.**
  1.05 keeps the reworked clips (35 as in VOL1.2, 23 re-authored) and now
  tunes `![wpn_rpg7]` position/orientation for them, so a vanilla-clip graft
  would fight the author's offset. The script would also refuse to run: it
  asserts byte-equal partitions. Whether the hold now looks right is an
  in-game check.
- **Bolt hold** (`norm_torso_6_aim_*`), **binoculars** (`norm_torso_13_aim_*`)
  and the **wounded crawl** (`xrr_wounded.omf`): these live in our own OMFs
  under `modded_stalker_animations/`, which load after every bank and shadow
  it. Nothing reads the bundled bank for them at runtime, so they carry over.
