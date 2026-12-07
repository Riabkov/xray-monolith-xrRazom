# Animation

Engine behaviour to know before you touch what the actor's body and hands play, in vanilla X-Ray and in
xrRazom: which torso clips the actor's weapon hold plays, how full-body gesture clips load and blend, and
how script hand animations displace HUD items. Each fact names the file and function it describes, so you
can re-check it against the tree. **Vanilla** marks engine or base-script behaviour; **xrRazom** marks
what this repo adds.

The peer avatar's device torso machine and gestures are in
[actor-and-avatar.md](actor-and-avatar.md#animation). [rendering.md](rendering.md) covers visuals, the
first-person camera and HUD; [physics.md](physics.md) covers collision and ragdolls. Where files live:
- A bare engine file is in `src/xrGame/`. `SkeletonAnimated.cpp` is under `src/Layers/xrRender/`;
  `level_script.cpp` is in `src/xrGame/`.
- `xrRazom/gamedata/scripts/` is xrRazom's Lua. Any other bare `*.script` is vanilla (base archive).

## Contents

- [Torso animation](#torso-animation) — which clips the actor's weapon hold plays.
- [Full-body gestures](#full-body-gestures) — the `modded_stalker_animations` folder, per-bone blends,
  the clip-end signal, frame 0.
- [HUD hand animations](#hud-hand-animations) — script hand anims and the items they displace,
  stopping them.

## Torso animation

**Vanilla: the actor's unzoomed weapon hold plays the `aim_1..3` clips.** `STorsoWpn::Create`
(`ActorAnimation.cpp`) builds a slot's torso set from `<base>_torso<n>_aim_<k>`:
- `aim_1` for idle, `aim_2` for walk, `aim_3` for run — the normal hold;
- `aim_0` for zoom.

These are third-person clips: the peer avatar and any actor model seen from outside play them. An
animation pack that puts fidget or idle-variation motions under the `aim_1..3` names makes the
ordinary hold shake.

## Full-body gestures

**Vanilla: every OMF in `actors\modded_stalker_animations\` loads with the stalker bank.** A visual
whose motion refs include `stalker_animation.omf` loads every OMF in that folder right after it
(`CKinematicsAnimated::Load`, `Layers/xrRender/SkeletonAnimated.cpp`), so their clips shadow earlier
ones of the same name. An OMF outside the folder loads only for a visual whose motion refs name it.
xrMPE's unprefixed crawl clips sit only in `soldier_animation.omf` (military visuals) and
`stalker_animation_new.omf` (referenced by nothing), so no actor visual resolves them; xrRazom ships its
own prefixed copies in `xrr_wounded.omf` in that folder.

**Vanilla: bones blend their local rotations one by one.** A clip that rotates `root_stalker` and
counter-rotates `bip01_pelvis` looks right on its own, but every blend into or out of it spins the body.
Vanilla clips keep `root_stalker` at identity; a turn belongs in the pelvis keys.

**Vanilla: a stop-at-end clip signals its end once.** `CBlend::update_play` calls the legs callback
(`legs_play_callback`, `ActorAnimation.cpp`), which invalidates `m_current_legs`; the next
`g_SetAnimation` replays a still-held full-body motion from frame 0. A looped clip wraps without a
callback and never reads as ended. So a clip family's handoff runs on the machine that renders it,
keyed to that signal, not to a sender's timing or a wall-clock timer.

**xrRazom: a scripted gesture starts at frame 0.** `g_SetAnimation`'s legs carry-over starts a new legs
clip at the walk phase (`pos = 0.5` on a move start) and writes `timeCurrent` only on the part-0 blend.
`CActor::g_SetAnimation` forces `pos = 0.f` when `xrr_full_body_motion()` is valid.

**xrRazom: the head part has its own hook.** `CActor::g_SetAnimation` calls `xrr_head_motion()` after a
full-body motion and before the `m_head_idle` fallback, so a gesture keeps the head and a talking avatar
gets `head_talk_0` ([actor-and-avatar.md](actor-and-avatar.md)) †. Vanilla plays a head talk clip only
for stalkers (`CStalkerAnimationManager::assign_head_animation`, `stalker_animation_head.cpp`).

## HUD hand animations

**Vanilla: script hand anims and the items they displace.** `player_hud::script_anim_play` returns
the clip's length and stops it itself at the end. While one runs, `player_hud::allow_activation`
refuses every slot switch (its only caller is `CInventory::Update`; a device show,
`CCustomDevice::ToggleDevice`, does not ask it); `allow_script_anim()` is false while a HUD item is
pending (reload, switch) or bored, or another script anim runs. A left-hand anim (hand 1) needs the
detector hidden first (`CCustomDevice::ForceHide`), as `actor_effects.script` does.
`script_anim_play` loads the section's `item_visual` on the spot, and `CKinematicsAnimated::Load`
(`Layers/xrRender/SkeletonAnimated.cpp`) is **fatal** for any motion file in the model's
`OGF_S_MOTION_REFS2` list that is not on disk. A HUD model exported against another mod's OMF works
for its author and crashes everyone else, so check its refs before shipping it.

**Vanilla: `game.stop_hud_motion()` stops any script hand motion, whoever started it.**
`StopHudMotion` (`level_script.cpp`) calls `g_player_hud->StopScriptAnim`. `game.stop_hud_anm(name,
force)` and `stop_all_hud_anms` (`StopBlendAnm`, `StopAllBlendAnms`) act on `.anm` blends instead.
