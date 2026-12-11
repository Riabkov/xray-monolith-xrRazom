# Mod notes — Dark Signal Amplified Footsteps Extended (Shrike & oleh5230)

GAMMA mod `472- Dark Signal Amplified Footsteps Extended - Shrike & oleh5230`, enabled in the
`G.A.M.M.A` profile. Its scripted footstep layer comes from Oleh's Extended MovementSFX. xrRazom's
port is `xrRazom/gamedata/scripts/mod_patches/xrr_patch_oleh_movement.script`.

## 1. It mutes the engine's actor steps

The engine plays a material step sound for every object, chosen by the object's material pair in
`gamemtl.xr`. The `creatures\actor` pairs name samples under `sounds\material\actor\step\`.

The mod ships 66 files under that folder, and all of them are silence: around −70 dB peak. Its audible
clips under `sounds\footstep\` peak between about −17 and −4 dB. Which files win:
- 472 sits above `275- Dark Signal Footsteps - Shrike` in the modlist, which ships 214 audible files in
  the same folder, so 472's silent copies shadow them.
- The live `gamemtl.xr` comes from `G.A.M.M.A. Footsteps`, and every `creatures\actor` step it names is
  one of 472's 66 silent files.

So for every object with the `creatures\actor` material, the engine's own step plays nothing:
- The local player hears only the mod's scripted `footstep_sounds` layer, which plays on `db.actor`
  alone.
- Every peer avatar is `creatures\actor` too, so without a port each avatar walks silently.
- NPCs use the `human` material and are unaffected.

## 2. The port onto the avatar

A mod that mutes an engine layer and replaces it with a script that runs only for the local player is
a class, not a one-off. The fix shape is to run the scripted layer for each avatar from the
`avatar_on_*` callbacks. `xrr_patch_oleh_movement.script` registers `avatar_on_footstep`,
`avatar_on_jump` and `avatar_on_land`, and plays the mod's mono step and servo clips positionally at the
avatar. It builds each path the way the winning MovementSFX copy does:
- steps are `footstep\<material><walk|sprint><n>`, with the count from `footstep_sounds.limit`, or 16 for
  a sprint on a `footstep_sounds.common_mats` surface;
- jumps are `jump\jump_<material><1..3>`;
- servos are `exo\servo_exo_<walk|jump|land>_<class>`, or `exo_legacy\` under the mod's legacy option,
  with the class from `oleh_sound_utils.exo_classes`.
The materials come from the mod's own `available_materials` tables.

Two limits:
- The engine plays a stereo clip in 2D, so every listener would hear it as their own. The mod's
  cloth, gear-rattle and landing clips are stereo, so they stay local.
- The port relies on this mod's silent engine samples staying on top. Without them, an avatar would
  step twice: the engine step and the ported one.

Verified in-game on the full GAMMA profile, where other mods also override step sounds and some ship
no mono clips. This mod without that set is not run †. The path scheme above replaced an older
`footstep\n_<material><n>` one that no installed copy ships.

## 3. Diagnosing a missing remote-player sound

When a sound for a remote player is missing on GAMMA but present in base Anomaly, measure the winning
sample's loudness first (for example `ffmpeg -i <file> -af volumedetect -f null -`). A silent sample
explains it without any engine path.
