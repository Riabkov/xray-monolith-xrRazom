> **STATUS: OBSOLETE — pivot is FEATURE-COMPLETE (2026-07-10).** This
> handoff captures a round-7/8 mid-loop snapshot (2026-07-09); rounds 9+
> resolved every gap below and the "Immediate next steps" list it points to.
> Final state: `docs/plans/xrr_actor_avatar_pivot.md`'s top status line and
> `.claude/memory/project_peer_actor_proxy.md`. Kept for the evidence trail
> only — do not treat anything below as current.

# Actor Avatar Pivot — session handoff (2026-07-09)

Paste-ready context for continuing the pivot in a fresh session. Read together
with `docs/plans/xrr_actor_avatar_pivot.md` (the plan + per-stage notes — keep
BOTH updated as work proceeds).

## Handoff prompt

> Continue the actor-avatar pivot on branch `actor-avatar-pivot` (rounds 1-7
> committed through a9ae7b130; do NOT commit new work until I say so).
> Next queued task: docs/plans/xrr_avatar_anims_followup_prompt.md
> (detector/PDA/use anims + throw anims). CXrrPeerAvatar (CActorMP-derived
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

## Current state (after third in-game test, 2026-07-09)

Branch `actor-avatar-pivot` off develop @ 9ef34e960. Rounds 1-7 all committed
(latest: feat ff57bbe7a fire/reload/GL/grenade replay + fix a9ae7b130 leg
snap/HUD twitch). Historical snapshot below is from the round-3 era. Working &
verified: spawn both sides, side subsystems clean, position + locomotion
(native interpolation), **aim direction (round-2 yaw fix confirmed)**, torso
aim tracking, team-heal HP UI. STILL FAILING after round 3: weapon never arms
("arm timeout" on both sides with the cast fix compiled in) — every remaining
chain link audited class-clean, so round 4 added decisive diagnostics (spawn
success log, timeout in_inv/act_slot split, avatar GE_OWNERSHIP_TAKE trace in
Actor_Events.cpp); next log pinpoints the broken leg. Round 4 also adopted the
proxy's relaxed unarmed stance natively in CActor::g_SetAnimation (xrr_relaxed
gate: in-session + no ActiveItem + normal stance; ID_Cycle_Safe fallback) —
see plan round-4 notes. History of earlier fixes below:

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
3. **Weapon never SPAWNED (root cause found, fixed in e22c90669)**:
   `spawn_weapon_entity` (xrr_mirror_weapon.cpp:158) gated on
   `smart_cast<CCustomMonster*>` — CActor is a SIBLING of CCustomMonster, so
   avatars silently early-outed and the arm request expired ("mirror weapon
   arm timeout" in the log = the fingerprint; check it's gone after rebuild).
   Fixed: cast widened to CGameObject (everything used lives there). The
   RENDER path was verified fully native-clean for actor parents: third-person
   branch → CInventoryOwner::renderable_Render → ActiveItem()->renderable_Render
   (same call stalkers make, no visibility gate); UpdateXForm reads parent hand
   bones with no CurrentEntity gate; GetHUDmode() false since we skip HUD
   attach. NO render-side changes needed or made.
4. Known hazard once weapons spawn: TWO activation channels exist for the
   avatar (per-update PLAYER_STATE slot apply — the vanilla contract — and
   PLAYER_EQUIPPED's ensure_weapon). If sender-side slot values ever skew
   (transient NO_ACTIVE_SLOT mid-switch), the weapon may briefly flap
   hide/show; converges because the STATE stream re-asserts. Watch for it in
   test; if visible, reconcile the channels (prefer the STATE slot as the
   single driver).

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

1. Rounds 1-5 COMMITTED (e22c90669 / 6758fad7f / 2a8ab5129) after test 4
   verified weapons (draw/holster/switch animated) + stance (torso placement
   fix landed in 6758fad7f; Actor_Events.cpp GE_OWNERSHIP_TAKE trace stripped
   pre-commit; the two mirror-weapon log improvements kept permanently).
2. Rounds 1-7 COMMITTED through a9ae7b130 (feat ff57bbe7a = fire/reload/GL/
   grenade replay; fix a9ae7b130 = leg snap + HUD twitch; see plan round-7
   note for full root causes): (a) stationary-turn leg snap = stale NET_Last
   (only CrPr refreshed it, CrPr needs the PHYS slice a stationary sender
   never ships) → apply_player_state now does NET_Last = N; (b) host
   first-person hands twitch = #SM+ function-statics in CActor::cam_Update
   shared across actor instances, avatar poisoned them → dummy-gated
   (ActorCameras.cpp); (c) avatar shooting = ACTOR_SHOTS was proxy-only →
   fire_mirror_shells + refill_weapon widened to CInventoryOwner, handler
   resolves avatars; bullets damage-free via vanilla SendHitAllowed
   non-control-actor gate.
   Test 7: (a)+(b) FIXED; (c) echoed — round 7b: xrr_on_weapon_shot's
   local-player branch was a CLASS test (smart_cast<CActor*>) so avatar
   replay shells rebroadcast as own shots → continuous-fire echo; re-gated
   on identity `pA == Actor()` (the Stage-2 pattern). Plus reload puppet:
   avatar now consumes AI_WEAPON_STATE via apply_weapon_state (raw
   SetState(eReload)+substate, proxy-identical) + reload SOUND on the begin
   edge via new CWeaponMagazined::xrr_play_reload_sound (positional 3D).
   Test 8: ALL VERIFIED. Round 7c: underbarrel GL replayed as a rifle shot —
   gl_mode/fire_mode were ALREADY on PLAYER_EQUIPPED but the avatar's
   apply_equipped dropped them; now applied proxy-style, deferred drain
   widened to CInventoryOwner (KEPT). Test 9 (effects-only replay): sound but
   no grenade → a parallel cosmetic-rocket layer was built and then REVERTED
   (two-sources-of-truth; it also suppressed the blast the existing
   target-aware gate deliberately lets through for NPC damage). Round 7d
   (final, in ff57bbe7a): the EXISTING proxy-era GL sync (5648373a6/02ebe5159 —
   ACTOR_SHOTS → fire_mirror_shells → Action(kWPN_FIRE) → real local
   LaunchGrenade; Explode's mirror-initiator gates already cover avatars via
   register_player_dummy's mirror-registry add) fixed at its two
   "is CActor ≠ is the player" gaps: (1) grenade-mode Action's safemode block
   → ParentIsLocalActor (was clearing the OBSERVER's safemode and dropping
   the launch); (2) LaunchGrenade mirror aim branch — avatars keep the
   hand-bone-driven get_LastFD() instead of falling to flat XFORM().k.
   Adjacent: HAND grenades (PLAYER_GRENADE_THROW) were still proxy-only on
   receive → handler widened to resolve_dummy_object +
   CXrrPeerAvatar::apply_grenade_throw (spawn half only; throw-arm animation
   stays a Stage-1 gap). Wire-neutral. Retest: GL shot from either side →
   observer sees launch + flying grenade + ONE explosion's damage; hand
   grenades both directions (grenade flies + explodes, no arm swing on the
   avatar = expected); rifle fire unregressed; observer-in-safemode watching
   an avatar GL shot keeps safemode.
3. Round 8 tested (test 10): use-item anim LANDED (grafted clips resolve on
   avatar visuals!), no prop; PDA/detector pose missing. Round 8b IMPLEMENTED,
   AWAITING BUILD+TEST (plan round-8/8b notes): (a) detector/PDA pose —
   XrrDeviceTorso turned out to be a CLIP SELECTOR (grafted
   norm_torso_*+detector_* / norm_torso_pda_* overlays), NOT a bone override;
   adopted natively via CActor virtual xrr_device_torso_motion (default
   invalid) consulted by g_SetAnimation after torso selection; the avatar
   owns an XrrDeviceTorso driven by note_detector_section (draw/holster
   phases included; binocs excluded — native weapon-channel pose). The
   round-8a m_torso[4]/xrr_device_in_hands mechanism was reverted.
   (b) item-use — handle_peer_anim widened to avatars; play_use_anim =
   native one-shot torso + shared ensure_prop visual for the duration
   (0x08 = cancel). (c) throws — drive_throw_pose (proxy missile puppet
   minus stalker anim call) on both receive paths + FLAG_RELOAD wind-up
   edges (eThrowStart/eReady); CBolt::Throw got the missing
   xrr_is_mirror_npc early-out (its body ran before CMissile::Throw's
   guard). ensure_detector now logs transitions/attach (mesh visibility in
   test 10 unconfirmed). (d) use-anim stuck at last phase — CBlend end
   callbacks fire ONLY for stop-at-end clips; xrr_use_* are looped, so the
   m_bAnimTorsoPlayed one-shot hold never released; fix = wire-duration
   deadline release in UpdateCL (proxy m_anim_deadline_ms parity, guarded on
   m_current_torso still being ours). Wire-neutral.
4. Remaining checkpoint-1 criteria: hits both directions, death ragdoll
   (verify no game-over on either side), save/load ignores avatar, flag-off
   regression (relaxed stance deliberately exempt — applies always).
5. Known accepted gaps: no strapped weapon on the avatar's back (Stage-3
   candidate via CWeapon strapped_mode on holster); no torch on avatars
   (ensure_torch fresh-spawn is CCustomMonster-gated — one-line widen when
   scheduled); conditions drift between health asserts; NV/PDA.cpp
   ParentIsActor sites deferred to Stage 2 audit; xrr_use_*/instrument clips
   absent from actor OMFs (graft via xRazom-anims pipeline).
6. Then Stage 2 (docs/plans/xrr_actor_avatar_pivot.md): monster-ability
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
