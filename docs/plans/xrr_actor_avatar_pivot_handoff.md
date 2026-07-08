# Actor Avatar Pivot — session handoff (2026-07-09)

Paste-ready context for continuing the pivot in a fresh session. Read together
with `docs/plans/xrr_actor_avatar_pivot.md` (the plan + per-stage notes — keep
BOTH updated as work proceeds).

## Handoff prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot` (all work
> uncommitted; do NOT commit until I say so). CXrrPeerAvatar (CActorMP-derived
> peer avatar) replaces CProxyStalker behind the LTX switch
> `[xrrazom] avatar_use_actor_class` (currently `true` in
> xrRazom/gamedata/configs/mod_system_xrr_proxy.ltx). Stage 0 passed; Stage 1
> (native state application) is implemented and mid test-fix loop — see
> "Current state" and "Immediate next steps" in
> docs/plans/xrr_actor_avatar_pivot_handoff.md, and the stage notes in
> docs/plans/xrr_actor_avatar_pivot.md. Rules: (1) never port proxy
> adaptations (CRemotePhysSync / XrrProxyActorAnim / weapon puppets) onto the
> avatar — fix the NATIVE actor path's gates instead; (2) vanilla behaviour
> byte-for-byte when xrRazom inactive — gate engine edits on
> xrr_is_player_dummy/ParentIsLocalActor; (3) I build (build.ps1) and test
> in-game — never build or commit yourself; (4) when in doubt about what a
> remote actor should receive, diff against vanilla CActor::net_Import_Base /
> CActorMP::net_Import — that contract has already caught two bugs.

## Current state (end of 2026-07-09 session)

Branch `actor-avatar-pivot` off develop @ 9ef34e960, everything **uncommitted**.
Two in-game test rounds done. Working: spawn both sides, side subsystems clean,
position + locomotion (native interpolation), torso aim tracking, team-heal HP
UI. Fixed since last test (NOT yet rebuilt/verified):

1. **Aim mirrored** → wire yaw conventions: sender ships `body_yaw =
   atan2(Direction().x,.z)` and `torso_yaw = cam->yaw` (camera member) — BOTH
   are negations of native `r_model_yaw` / `r_torso.yaw` (`GetWorldYaw()` is
   `-yaw`; XFORM builds with `rotateY(-r_model_yaw)`). Fixed by negating both
   in `apply_player_state`. Pitch/roll ship in native convention (no change).
   Expect this to also absorb most of the reported stationary-turn leg snap
   (mirror doubled every angular error); if snap persists, the native lever is
   the mcTurn mstate path, NOT custom smoothing.
2. **Weapon invisible / no switching** → vanilla contract divergence: vanilla
   applies the ACTIVE SLOT on every state update (Actor_Network.cpp:372-385);
   we ignored the AI_FLAGS slot byte on avatars. Now applied (wire slot 0 =
   NO_ACTIVE_SLOT; Activate() used for holster too — animated, deliberate
   deviation from vanilla's instant SetActiveSlot). Actor bodies have no strap
   visuals, so an inactive weapon is invisible — that's why "no weapon
   anywhere".
3. A background investigation into the third-person render path of an
   actor-held drawn weapon was still running at session end (checking for any
   extra visibility gate à la "actor weapon = HUD renders it"). ITS REPORT MAY
   BE LOST — if after rebuild the weapon still doesn't render once drawn,
   re-investigate: CWeapon/CInventoryItem::UpdateXForm actor-parent branch,
   need_renderable()/RenderHud flags, CInventoryOwner::renderable_Render in
   CActor::renderable_Render's third-person branch (Actor.cpp:2266).

## Divergence table vs vanilla remote-actor contract (maintain this!)

health ✓(clamped>0, death only via PLAYER_DIED) · pos/timestamps ✓ ·
o_model/o_torso yaw ✓(negated from wire) · pitch/roll ✓ · unaffected_r_torso +
cam write ✓ · mstate ✓(direct + NET_Last) · p_accel/p_velocity = vel (proxy
precedent, fine) · radiation deliberately ignored · ActiveSlot ✓(per-update,
the vanilla driver of draw/holster/switch) · NET_A/CrPr ✓(+ SetNumCrSteps
arming that vanilla's M_CL_UPDATE handler did — the ONLY m_bNeed_CrPr setter) ·
setVisible/setEnabled ✓ via process_packet · id_Team/Squad/Group not sent (SP
n/a).

## Engine-side inversions fixed so far (pattern: "is CActor" ≠ "is the player")

- emit_join_sync_to + xrr_on_object_net_spawn skipped ALL CActors before their
  dummy branch (avatars never announced) — dummy handling hoisted, ID-keyed.
- CActor::Die = game_over trap (start_tutorial under always-true
  IsGameTypeSingle) — avatar's Die routes via CEntityAlive::Die (ragdoll kept).
- CHudItem::ParentIsLocalActor() (new) = ParentIsActor minus
  xrr_is_player_dummy — used at 4 g_player_hud attach sites (WeaponMagazined /
  WeaponKnife / Missile / Artefact switch2_Showing; avatar weapons must take
  the NPC motion_length timer path, and attaching evicted the REAL player's
  HUD item), + Weapon.cpp set_safemode, WeaponFire.cpp StopSprint,
  Weapon.cpp UpdateSecondVP (avatar was driving the LOCAL player's safemode /
  sprint / second viewport).
- resolve_dummy_object / resolve_dummy_at_index: RPC + Lua accessors resolve at
  CObject/CEntityAlive level, class-dispatch proxy vs avatar.

## Immediate next steps

1. User rebuilds + retests checkpoint 1: aim direction, stationary-turn snap,
   weapon draw/holster/switch + world render, plus regression of what already
   worked (movement, HP UI, no HUD corruption on the local player).
2. Remaining checkpoint-1 criteria after that: hits both directions, death
   ragdoll (verify no game-over on either side), save/load ignores avatar,
   solo untouched, flag-off regression.
3. Known accepted Stage-1 gaps (do NOT chase yet): no ACTOR_SHOTS replay
   (no muzzle flash from avatar), no reload/strap/FDDA/grenade puppeting, no
   torch/detector, conditions drift between health asserts, NV/PDA/detector
   ParentIsActor sites deferred to Stage 2 audit.
4. Then Stage 2 (docs/plans/xrr_actor_avatar_pivot.md): monster-ability
   identity re-gate FIRST (~15 sites, smart_cast<CActor*>(enemy) →
   `pA == Actor()`), then our-code exclusivity audit, then measure-first
   faction/goodwill/quest fixes, one commit each.

## Key files (this branch's additions)

- src/xrGame/xrRazom/player/xrr_peer_avatar.h/.cpp — the class (all Stage 1
  logic lives here; RPC dispatch in net/xrr_rpc_player_sync.cpp).
- src/xrGame/actor_mp_client.h — process_packet/postprocess_packet now
  protected (reuse, not copy).
- docs/plans/xrr_actor_avatar_pivot.md — plan + Stage 0/1 notes + debugging
  rounds; memory: .claude/memory/project_peer_actor_proxy.md.
