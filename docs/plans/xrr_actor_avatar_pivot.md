# Actor Avatar Pivot — CProxyStalker → CActor-derived peer avatar

Branch: `actor-avatar-pivot` (off develop @ 9ef34e960).
Status: **FEATURE-COMPLETE (2026-07-10).** All stages below shipped and
user-tested through Stage 4 (`CProxyStalker` unhooked) plus the post-Stage-4
gap sweeps (weapon-state edge consolidation proto 37/38, throw + GL-toggle
edges, RPG-7/RG-6/SSRS launcher aim, head torch, spine/shoulder pitch-bend
gate). Remaining work is the pre-merge housekeeping pass
(`docs/plans/xrr_premerge_pass_prompt.md`) and the merge to `develop` itself.
See `.claude/memory/project_peer_actor_proxy.md` for the authoritative
rollup. Historical per-stage notes below are kept as the implementation
record; `xrr_actor_avatar_pivot_handoff.md` (same folder) is an obsolete
mid-loop snapshot — do not use it as current state.

## Stage 1 implementation notes (2026-07-08)

- `CActorMP::process_packet/postprocess_packet` made protected (was private) —
  the avatar reuses the vanilla snapshot fan-out instead of copying it.
- `CXrrPeerAvatar::apply_player_state`: PLAYER_STATE delta → `net_update`
  (+ `net_update_A` when PLAYER_PHYS present, which is always paired with
  AI_POS on the send side) → `process_packet`/`postprocess_packet` → the
  engine's own NET/NET_A → CrPr → `make_Interpolation` → `g_sv_Orientate` →
  `g_SetAnimation(mstate_real)` chain. mstate is applied DIRECTLY (the wire
  already carries the sender actor's `mstate_real` bits — no mapping layer
  needed; lean lookout bits ride along natively). Health owner-authoritative,
  clamped >0 (death only via PLAYER_DIED). Phys-less AI_POS packets (join-seed
  full state) hard-place via `movement()->SetPosition`.
- `apply_equipped` (MVP slice): `ChangeVisual` full-body swap + weapon via the
  class-agnostic `MirrorRegistry::ensure_weapon`.
- `Hit` override: relay pair (`xrr_relay_npc_hit_to_peer` +
  `xrr_send_peer_actor_hit`) then swallow — this IS the avatar's damage shield
  (CActor has no invulnerable() gate).
- `Die` override: **CActor::Die is a class-B trap** — under IsGameTypeSingle it
  flips the death camera, hides game UI and `start_tutorial("game_over")` (the
  HOST would game-over when a peer avatar dies). Route: `conditions().SetHealth(0)`
  + `CEntityAlive::Die(who)` — ragdoll still fires (entity_alive.cpp:361
  `in_Die()`), game-over path skipped.
- RPC dispatch: `resolve_dummy_object` (object-level) + class dispatch in
  PLAYER_STATE (common epilogue hoisted to `finish_player_state`),
  PLAYER_EQUIPPED, PLAYER_DIED. Grenade-throw / PEER_ANIM / ACTOR_SHOTS remain
  proxy-only (silent null for avatars).
- Known Stage 1 gaps (accepted, later stages): no shot replay for avatars
  (ACTOR_SHOTS proxy-only → no muzzle flash/fire sound from the avatar; hits
  still land via the shooter's local hit detection + relay), no reload/strap/
  grenade puppeting, no FDDA anims, no torch/detector, conditions tick locally
  between health re-asserts (bounded drift).
- Checkpoint 1 (plan §Stage 1) applies: walk/run/sprint/crouch/jump animation
  from native g_SetAnimation, smooth interpolation, aim yaw/pitch torso twist,
  weapon in hands, hits both directions, death ragdolls, save/load ignores
  avatar, solo untouched.

## Stage 1 debugging round (2026-07-09, after first in-game test)

First test: torso tracked aim (proved state packets + bones flow) but position/
legs frozen, weapon wedged mid-draw, team-heal HP UI empty. Three root causes,
all fixed:

1. **CrPr pipeline never armed** (position + body yaw + leg anims frozen).
   `postprocess_packet` registers in `pObjects4CrPr` but the ONLY setter of
   `m_bNeed_CrPr` is `Level().SetNumCrSteps()` — called in vanilla MP by the
   M_CL_UPDATE message handler which our RPC path bypasses. Without it
   `make_NetCorrectionPrediction` (Level.cpp:1033) never runs → PH_B/I/A_CrPr
   never fire → `NET_Last` (feeds g_sv_Orientate yaw + mstate) and
   `m_bInInterpolation` (feeds make_Interpolation → SetPosition) starve.
   `CRemotePhysSync::on_net_physic` has a comment naming this exact trap.
   Fix: arm it in `apply_player_state` after `postprocess_packet`
   (CalcNumSteps(GNS lag), floor 1 on LAN, activation-step set) + per-frame
   `make_Interpolation()` in `UpdateCL` override (native virtual — cadence fix,
   not a port; scheduler-cadence-only reads as stepped motion).
2. **Weapon wedged in eShowing + all switches blocked + local-player HUD
   eviction.** `ParentIsActor()` is a CLASS test (HudItem.cpp:980) — true for
   the avatar → its weapon attached into the single global `g_player_hud`
   (evicting the real player's item!), then `PlayHUDMotion`'s HUD prologue
   fails (no hands rig for a remote body) → `m_bStopAtEndAnimIsRunning` never
   armed → `OnAnimationEnd(eShowing)` never fires → `CInventory::Update`
   (Inventory.cpp:839) refuses every later slot switch (deactivate only starts
   from eIdle). NPC weapons advance via the non-attached `motion_length` timer
   path — the avatar must take that same path.
   Fix: new `CHudItem::ParentIsLocalActor()` = ParentIsActor minus
   `xrr_is_player_dummy(parent id)` (ID-based → vanilla byte-for-byte), used at
   the 4 attach sites (WeaponMagazined/WeaponKnife/Missile/Artefact
   switch2_Showing) + 3 local-singleton reachers found in the same sweep:
   Weapon.cpp set_safemode (avatar draw cleared HOST safemode!),
   WeaponFire.cpp StopSprint (avatar fire stopped HOST sprint),
   Weapon.cpp UpdateSecondVP (avatar scope drove HOST's global second
   viewport). Deferred to Stage 2 audit: NV block (Weapon.cpp:1407, drives
   avatar's own NV — self-contained), PDA.cpp ParentIsActor sites (avatar
   never carries PDA in MVP), CustomDevice/Flashlight/flare attach (behind
   their own ParentIsActor gates; detector/torch are Stage 3).
3. **Team-heal HP UI empty**: Lua HUD accessors resolved via
   `smart_cast<CProxyStalker*>` (xrr_net_script.cpp) → null for avatars. Fix:
   `resolve_dummy_at_index` at CEntityAlive level (nickname via CInventoryOwner,
   health via GetfHealth — class-agnostic).

Rule applied throughout (see guiding constraints): every fix arms/corrects the
native path; nothing was ported from CRemotePhysSync/XrrProxyActorAnim/puppets.

Round 3 (post-commit cd4c18e70): weapon "not anywhere" root cause = the weapon
entity was never SPAWNED — `spawn_weapon_entity` (xrr_mirror_weapon.cpp:158)
required `smart_cast<CCustomMonster*>`; CActor is a sibling class, so avatars
early-outed silently and the arm entry expired ("mirror weapon arm timeout"
log line = fingerprint). Cast widened to CGameObject. Render path verified
fully native-clean for actor parents (no changes): third-person branch →
CInventoryOwner::renderable_Render → ActiveItem()->renderable_Render (the
same ungated call stalkers make); UpdateXForm has no CurrentEntity gate;
GetHUDmode() false via the ParentIsLocalActor non-attach. Residual watch item:
the avatar has two activation channels (vanilla per-update STATE slot +
EQUIPPED ensure_weapon) — transient slot skew mid-switch may flap the weapon;
converges via the STATE re-assert, reconcile if visible in test.

## Stage 1 debugging round 4 (2026-07-09, after second in-game test)

Test result: aim direction + locomotion/reposition CONFIRMED FIXED (round-2
yaw negation + CrPr verified). Still failing: weapon never arms (barehands,
no swap anims) — "arm timeout" fires on BOTH sides even with the round-3 cast
fix compiled in (exe 00:35:27 vs session 00:36+, fix was in the build).

Static audit of the remaining chain found every link class-clean for actor
parents: ensure_weapon/reconcile/drain resolve at CInventoryOwner/CObject;
spawn_item + xrServer::Process_spawn + g_sv_Spawn + cl_Process_Event are
class-agnostic; CActor::OnEvent(GE_OWNERSHIP_TAKE) takes unconditionally
(actors skip the weight gate; CXrrPeerAvatar::OnEvent chains CActor's);
CInventory::Take pushes m_all before placement; CInventory::Update processes
the deferred slot switch for non-viewed owners; avatar UpdateCL reaches
UpdateInventoryOwner via CActor::UpdateCL. Note the timeout text lies: it also
fires when the item IS in m_all but never becomes ActiveItem (reconcile's
active-check loops false). Instrumented for the next run (all three no-op
outside a session):

1. `spawn_weapon_entity` logs `mirror weapon fallback spawned <sec> -> id=N
   parent=M` after a successful Process_spawn (the old silent-success hole).
2. Arm-timeout message now reports `want=<sec> in_inv=0|1 act_slot=N act=<sec>`
   — splits spawn/ownership-leg failure from activation-leg failure.
3. Actor_Events.cpp GE_OWNERSHIP_TAKE logs avatar takes (id, section,
   can_take) behind xrr_is_player_dummy(ID()).

Stance (second test finding): avatar idles in the weapon-ready pose — vanilla
barehand selection is ST->m_torso_idle + ST->legs_idle (ready _0 set). Per
user direction, the proxy's relaxed-posture layer was adopted NATIVELY into
CActor::g_SetAnimation (NOT ported as a proxy adaptation): `xrr_relaxed` =
in-session && no ActiveItem && normal stance → standing legs norm_idle_1,
torso overlay norm_torso_0_{idle,walk,run}_1, moving legs norm_{walk,run}_
{fwd,back,ls,rs}_1 — all via ID_Cycle_Safe with silent fallback to the _0 set
when the actor OMF lacks a clip (walk/run _1 legs existed only in the grafted
proxy OMF; idle_1 variants are expected in the vanilla actor set). Applies to
every CActor in-session (avatar + local third-person body — explicitly
requested); solo/flag-off selection byte-identical (gate short-circuits).
Crouch/climb/sprint keep vanilla sets. Follow-up if relaxed walk/run wanted:
graft the _1 gait clips into the actor OMF (xRazom-anims pipeline).

## Stage 1 debugging round 5 (2026-07-09, after third in-game test)

Test result: **weapons ARM — draw/holster/switch with animations work** (the
round-3 CGameObject cast was the fix; the previous "still failing" test
evidently ran a stale exe). Two findings:

1. **Unarmed torso stayed weapon-ready; legs went relaxed.** Placement bug:
   the live unarmed torso path is the `else if (!m_bAnimTorsoPlayed)` branch
   paired with `if (H)` (ActorAnimation.cpp ~682, Alundaio's "no weapon"
   comment — sets m_torso[4] binocular-arms), NOT the final `if (!M_torso)`
   fallback where round 4 put the override (only reached when the anim tables
   themselves are invalid). Relaxed override duplicated into the live branch;
   fallback copy kept. Legs relaxing proves the _1 clips resolve on actor
   visuals and the gate logic works.
2. **Session gate removed (user decision):** relaxed stance now applies to any
   unarmed actor — solo third-person/shadow included. `xrr_relaxed` =
   normal stance + no ActiveItem; xrr_engine_bridge include dropped from
   ActorAnimation.cpp (no longer needed). This is a DELIBERATE vanilla-visible
   behaviour change (user: "changes to actor own animation state machine can
   be not session guarded") — the flag-off/solo byte-for-byte criterion is
   waived for this specific feature.

Remaining known gap reported by test: no strapped weapon on the avatar's back
(inactive weapon invisible — actors never render non-active items). Already an
accepted Stage-1 gap; the vanilla-aligned future mechanism is CWeapon
strapped_mode (the stalker strap path) driven on holster, Stage 3 candidate.
**RESOLVED (2026-07-09) — see "Strapped-weapon back-sling" below.**

### Strapped-weapon back-sling (2026-07-09, uncommitted — awaiting test)

Implements the mirror-NPC strap look for the avatar. Plan:
`docs/plans/xrr_weapon_strap_visual_prompt.md`. Wire-neutral (FLAG_STRAPPED
already on the wire). Files: `xrr_peer_avatar.h/.cpp`, `ActorAnimation.cpp`.

The prompt's model was *two* pieces (strapped_mode + a g_WeaponBones override).
Tracing the receive path surfaced a **third, load-bearing** piece the prompt's
premise missed: the strapped weapon is NOT the ActiveItem on the receiver.
`resolve_proxy_weapon` case 3 fires only when the sender's ActiveItem is null
(holstered to fists), so PLAYER_STATE ships `slot = GetActiveSlot() =
NO_ACTIVE_SLOT`; `apply_player_state`'s per-tick `Activate(0)` then *deactivates*
the weapon → it isn't rendered at all (not "at the hand" as the prompt assumed).
So the fix is three coordinated parts:

1. **Keep the weapon active while strapped** (`apply_player_state`): skip the
   `Activate(active_slot)` deactivate when `want_strap` — PLAYER_EQUIPPED already
   holds the item in its last-held slot (case 3 sends that slot, not 0). Then an
   **animated holster/draw gesture** (not a bare `strapped_mode(true)`, which
   teleports the weapon to the back).
2. **`CXrrPeerAvatar::g_WeaponBones` override**: when the active weapon is in
   strapped_mode, return its LTX strap bones (`strap_bone0/1` = bip01_spine2/
   spine1, which CActor already binds on its own outfit skeleton —
   Actor_Network.cpp:889), cached per weapon ID like CObjectHandler's mutable
   m_strap_* cache. `BI_NONE`-missing → falls back to the vanilla hand bones
   (inherited) rather than parenting to BI_NONE (CObjectHandler has no such
   guard; the avatar's OMF rig warrants one).
3. **Empty-hand POSE while slung** (`ActorAnimation.cpp` g_SetAnimation +
   `xrr_torso_pitch_active`): because the weapon is now kept active, the actor's
   pose selector would otherwise pick the weapon-ready torso. Gate on the
   weapon's own `strapped_mode()` flag — only stalkers/mirrors/avatars ever set
   it, never a real local-player CActor, so solo/vanilla is byte-for-byte
   unchanged — routing strapped into the existing relaxed empty-hand path and
   suppressing the spine pitch-bend. Weapon rendering reads
   inventory().ActiveItem() directly, unaffected by the pose-only `_i` null.

Safemode (B) is unaffected — a lowered in-hand weapon has strapped_mode()==false,
so none of the three branches fire; it stays in hand, lowered, as before.

**Follow-up (2026-07-09, test 1): holster/draw teleported (no gesture).** First
pass set `strapped_mode(true)` immediately on the FLAG_STRAPPED edge → the weapon
snapped to the back, and re-draw played the *previous* weapon's holster (weapon
TP'd to hand + holstered). Fix = port the retired CProxyStalker's timed gesture
state machine verbatim (`apply_strap_transition` + `update_strap_transition`,
mirroring vanilla `CObjectActionStrapping`'s animate-first-then-sling order):
holster edge → raw `SetState(eHiding)` (weapon stays in hand, torso plays
TW->holster) → flip `strapped_mode(true)` after a ~700 ms window; draw edge →
`strapped_mode(false)` + `SetState(eShowing)` (TW->draw) → eIdle after ~600 ms.
Raw `SetState` only signals `g_SetAnimation`'s torso selector (does not run the
weapon's own hide/show machine); re-asserted each UpdateCL. The
`weapon_switch_in_flight` (GetActiveSlot != GetNextActiveSlot) guard defers/
releases the gesture during a real slot switch (the proxy's "swap double-draw"
fix) — switching from a slung weapon to a different one leaves the outgoing
weapon slung (it vanishes on the back as the new one draws, no TP-to-hand); its
lingering strapped_mode is invisible (deactivated weapons don't render) and
clears on its next draw. Composes with piece 3: during the gesture strapped_mode
is false (weapon in hand, holster/draw pose), flipping true only when slung
(empty-hand pose).

## Stage 1 round 6 (2026-07-09): aim/zoom + safemode reflection (committed 0053a8482)

Rounds 1-5 committed (e22c90669 weapon-arm fix, 6758fad7f relaxed stance,
2a8ab5129 docs). Weapons + stance user-verified in test 4; user then targeted:
avatar holds one (ready/"aim") pose — RMB zoom and safemode not reflected.

No wire change needed: derive_player_flags (xrr_player_sync.cpp) already ships
FLAG_AIM (= sender weapon IsZoomed; mutually exclusive with FLAG_SAFE — the
sender's else-branch means safemode wins) and FLAG_SAFE (= actor is_safemode)
in the PLAYER_STATE AI_FLAGS byte; the proxy consumed them in apply_flags, the
avatar simply dropped the byte. Fix = pass `flags` into
CXrrPeerAvatar::apply_player_state and drive the EXACT native inputs
g_SetAnimation reads for the armed-idle pose triple (ready / TW->zoom /
TW->safemode):

- safemode: direct `m_bSafemode` member write (protected in CActor, we ARE a
  CActor). NOT CActor::set_safemode — that reaches the global g_player_hud and
  fires eOnWeaponLowered/Raised Lua callbacks (local-player machinery).
- zoom: new minimal `CWeapon::xrr_set_zoom_state(bool)` (Weapon.h, public,
  flag-only). NOT OnZoomIn/OnZoomOut — those carry screen DOF, pickable DOF,
  NV/binocular effectors and g_player_hud writes. Vanilla-MP precedent exists
  (net_Import's Remote() branch calls OnZoomIn/Out) but is sloppy about the
  globals; the flag is the only input the third-person animation reads.
  Engine-initiated OnZoomOut on holster (OnHiddenItem / OnH_B_Chield) clears
  the flag — pre-existing NPC-weapon path, and the per-tick STATE stream
  re-asserts on the next update.

Checkpoint: sender ADS → avatar plays the zoomed torso pose; sender B-key
lower → avatar plays safemode pose; release → ready pose. Binoculars glassing
also rides FLAG_AIM.

Test 5 result: zoom ✓, safemode pose ✓ but body not RELAXED — the proxy
treated safemode as full relaxed posture (norm_torso_<slot>_*_1 lowered-arms
overlay + relaxed _1 legs), vanilla TW->safemode only lowers the weapon.
Ported natively (committed 0053a8482): xrr_relaxed gate extended to
`!ActiveItem() || m_bSafemode`; armed eIdle (non-knife) tries
xrr_relaxed_torso_motion(ka, W->animation_slot(), idx) with TW->safemode
fallback, guards identical to the proxy (not zoomed / not sprint / not
crouch); helper generalized to take the anim slot (0 = fists). Knife/
grenade/artefact keep the ready stance — proxy parity.

## Stage 1 round 7 (2026-07-09): leg snap + host HUD twitch + avatar shooting

Rounds 1-6 COMMITTED (…, 0053a8482 zoom/safemode, 78792b5a7 docs) after test 6
verified zoom + relaxed safemode. Three polish items (committed: fix
a9ae7b130 = items 1-2, feat ff57bbe7a = item 3 + rounds 7b-7d below):

1. **Stationary-turn leg snap — root cause found.** Vanilla never interpolates
   model yaw (Actor_Network.cpp:1276 is commented out in vanilla); legs move
   only when g_sv_Orientate copies NET_Last.o_model. But NET_Last refreshes
   ONLY in PH_B_CrPr, which arms exclusively off the PLAYER_PHYS slice — and
   the sender pairs PHYS with AI_POS, which a STATIONARY actor never ships. A
   standing turn streamed fresh AI_YAW while g_sv_Orientate read a stale
   NET_Last: torso tracked (written directly), legs froze, next PHYS slice
   snapped them by the accumulated angle. Fix: apply_player_state refreshes
   `NET_Last = N` right after process_packet (N carries current-value
   fallbacks, so it is exactly what PH_B_CrPr would assign). Legs now step at
   AI_YAW delta cadence (~2°) with the mcTurn shuffle anim from wire mstate.
2. **Host first-person hands twitch after peer join — root cause found.** The
   #SM+ HUD-sway block at the tail of CActor::cam_Update uses function-STATIC
   cam_yaw_prev / cam_pitch_prev / freelook_last_frame — shared across ALL
   actor instances. The avatar (a full CActor running cam_Update, unlike the
   old proxy) overwrote them with its camera angles every frame, so the local
   player's pass measured (own yaw − avatar yaw) → fFPCamYaw/PitchMagnitude
   spiked → hands twitched on turns. Fix: dummies skip the block
   (xrr_is_player_dummy gate, ActorCameras.cpp; their fFPCam* members are
   never read — HUD inertia reads the local Actor()'s). Everything else in
   cam_Update is per-instance members (verified fPrevCamPos /
   current_ik_cam_shift / vPrevCamDir are members).
3. **Avatar shooting (muzzle flash / sound / shells / tracers).** ACTOR_SHOTS
   was resolve_proxy-only. fire_mirror_shells + MirrorRegistry::refill_weapon
   widened CAI_Stalker* → CInventoryOwner* (everything used lives there);
   handle_actor_shots resolves via resolve_dummy_object at
   CEntityAlive/CInventoryOwner level. The avatar chain is fully native:
   inventory().Action(kWPN_FIRE) → FireStart → state_Fire per-shell effects;
   bullets are damage-free WITHOUT new gates — vanilla SendHitAllowed already
   returns false for any CActor that is not CurrentControlEntity (the same
   role the xrr_is_mirror_npc gate plays for stalker mirrors); shot camera
   effector goes to the avatar's own per-instance Cameras(); misfire guard
   e9d07c0ab already covers dummies.

Retest: stationary turn on either side → legs follow with turn animation, no
snap; host hands steady on turns with peer connected; peer/host fire → other
side sees muzzle flash + hears shot + shells eject; NO double damage on NPCs
(SendHitAllowed) and no recoil on the OBSERVER's screen.

Test 7 results: leg snap FIXED, hands twitch FIXED. Shooting: one shot made
the observer's dummy fire CONTINUOUSLY + no reload animation. Round 7b fixes:

1. **Continuous fire = ACTOR_SHOTS echo loop.** xrr_on_weapon_shot's local-
   player branch was `smart_cast<CActor*>(parent)` — a CLASS test ("is CActor
   ≠ is the player" again). The avatar's replayed shells re-entered the hook,
   were rebroadcast as the OBSERVER's own shots, replayed on the other side,
   and the echo self-sustained. Fix = identity re-gate `pA == Actor()`
   (xrr_ai_broadcast.cpp:570) — the exact Stage-2 re-gate pattern. The old
   proxy never hit this because CProxyStalker isn't a CActor.
2. **Reload puppet for avatars.** AI_WEAPON_STATE (already on the wire and
   consumed by the proxy) now drives CXrrPeerAvatar::apply_weapon_state —
   same raw SetState(eReload)+SetReloadState puppet as the proxy (weapon's
   own reload machine is mistimed and short-circuits on a full mag);
   g_SetAnimation reads GetState()/GetReloadState() natively for the reload
   torso phases. Release on any non-reload state delta (guarded: only from
   eReload, ACTOR_SHOTS may own eFire); slot-switch-in-flight wedge kept.
   Reload sound (user request): raw SetState skips switch2_Reload's
   PlayReloadSound, so the puppet plays it via a minimal public wrapper
   (CWeaponMagazined::xrr_play_reload_sound) on the BEGIN edge only —
   positional 3D at the weapon (GetHUDmode false). Tri-state phase sounds
   (open/add/close) not split out — one reload sound per reload.

Test 8: shooting/sounds/reload all VERIFIED. New finding: underbarrel GL shot
replays as a REGULAR rifle shot on the dummy. Round 7c:

- gl_mode was ALREADY synced (PLAYER_EQUIPPED carries fire_mode + gl_mode;
  sender re-ships on change, xrr_player_sync.cpp:1070) — the avatar's MVP
  apply_equipped simply DROPPED both. First instinct (new wire flag on
  ACTOR_SHOTS + proto bump) was WRONG — user pointed at the existing sync.
- Fix: avatar apply_equipped now takes fire_mode + gl_mode and applies them
  proxy-style (SetFireMode + SetGrenadeLauncherMode on ActiveItem); the
  deferred-equip drain's CProxyStalker gate widened to CInventoryOwner.
- Test 9 (effects-only GL replay): launch sound but no grenade/explosion.
  WRONG TURN, reverted: a parallel "cosmetic rocket" layer (xrr_replay_gl_launch
  + a cosmetic-explosive registry in xrr_destroyable_sync suppressing the
  ENTIRE blast in CExplosive::Explode) was built without finding the EXISTING
  GL sync — the two-sources-of-truth smell, and actively wrong: the existing
  target-aware blast gate deliberately lets NPC damage flow (host-authoritative
  when the host replays a peer's launch); suppressing the whole blast would
  have killed NPC damage from peer GL fire.

Round 7d (final, in ff57bbe7a): ride the EXISTING system (commits 5648373a6 +
02ebe5159, proxy-era): gl_mode on PLAYER_EQUIPPED → ACTOR_SHOTS →
fire_mirror_shells → refill_weapon (GL override fills the swapped-in GL mag +
re-attaches the rocket; PerformSwitchGL also attaches one at mode entry) →
inventory Action(kWPN_FIRE) → grenade-mode Action → a REAL local LaunchGrenade
on the observer. Damage was ALREADY avatar-correct: register_player_dummy puts
dummies in the mirror registry, so Explode's xrr_is_mirror_npc(Initiator())
gates hold (frag suppression + target-aware blast: NPC damage local, player
damage only via PEER_ACTOR_HIT). Avatars fell out of this chain at exactly two
"is CActor ≠ is the player" inversions, both fixed:

1. Grenade-mode Action's safemode block (WeaponMagazinedWGrenade.cpp:295) —
   `ParentIsActor() && Actor()->is_safemode()` cleared the OBSERVER's safemode
   and dropped the launch → `ParentIsLocalActor()` (5th site of that gate).
2. LaunchGrenade's firer_is_mirror aim branch casts CCustomMonster (NET_Last
   torso formula) — an avatar fell to flat `XFORM().k` (no pitch). Avatars keep
   `get_LastFD()` instead: their weapon XFORM is natively hand-bone-driven
   (UpdateFireDependencies_internal: vLastFD = weapon XFORM +Z), unlike
   script-animated proxies whose LastFD was zero. Zero-magnitude fallback to
   XFORM().k kept. (CActor::g_fireParams is unusable for dummies — it reads the
   LOCAL g_player_hud pick.)

  Kept from 7c: fire_mode/gl_mode applied in avatar apply_equipped + deferred
  drain (CInventoryOwner-wide). Reverted: xrr_replay_gl_launch +
  xrr_play_gl_shot_effects, the cosmetic-explosive registry
  (xrr_destroyable_sync + engine bridge + Explosive.cpp edits), and the pre-arm
  RefillMagazineForMirror calls (redundant — mode entry attaches the rocket,
  refill_weapon re-arms per shell). Wire-neutral, no proto bump.

Adjacent fix found while auditing: HAND grenades (PLAYER_GRENADE_THROW — the
CMissile::Throw channel, which GL never touches) resolved via proxy-only
resolve_proxy, so avatar-era peer hand grenades were silently dropped on
receive. Handler widened to resolve_dummy_object: the spawn half
(PendingPeerGrenade enqueue, initiator-ID'd for Explode's mirror gates) is
class-agnostic — CXrrPeerAvatar::apply_grenade_throw added (enqueue only);
drive_throw_animation stays proxy-gated (avatar missile puppeting = accepted
Stage-1 gap: grenade flies + explodes, no arm swing).

  NOTE (accepted gap): RPG7/RG6/SSRS have the same CCustomMonster-else-XFORM
  aim pattern — avatars firing those aim flat but work; same 3-line fix if
  ever measured to matter.

## Stage 1 round 8 (2026-07-09): detector/PDA/item-use + throw anims (awaiting test)

Both items rode EXISTING channels; wire-neutral, no proto bump. Existing-sync
findings first (per the round-7c rule):

- **Detector/PDA already on the wire**: PLAYER_EQUIPPED's `detector` field
  carries detector OR binoc OR PDA-in-hand section
  (read_active_detector_section); the sender masks the active slot to
  NO_ACTIVE_SLOT while a PDA is in hand (xrr_player_sync.cpp:642) — so the
  avatar can NEVER pose a PDA from an ActiveItem (memory's "PDA rides the
  weapon channel" is wrong for the live channel; resolve_proxy_weapon
  explicitly excludes CPda). The join-time deferred-equip drain ALREADY
  applied ensure_detector/ensure_torch to avatars class-agnostically — only
  the live apply_equipped dropped the field.
- **ensure_detector has two halves**: mesh attach (script_attachment on
  bip01_l_hand, CGameObject-level — avatar renders it via CGameObject::
  renderable_Render → RenderAttachments, verified reachable from the actor
  third-person branch) and the stalker-only XrrDeviceTorso pose (no-ops on
  actors, NOT ported).
- **Item-use rides PEER_ANIM** (xrr_on_actor_item_use → rpc_peer_anim_item,
  motions xrr_use_eat/drink/…): receive was resolve_proxy-only.
- **Throw wind-up already on the wire**: FLAG_RELOAD is repurposed as
  "sender's CMissile is eReady" (derive_player_flags; AI_WEAPON_STATE samples
  CWeapon only, so missiles never ride it) — the proxy consumed it in
  apply_fire, the avatar dropped it.
- **Bolts already ride PLAYER_GRENADE_THROW**: the CMissile::Throw send hook
  fires for any actor-parented missile (CBolt::Throw chains into it), and the
  receive drain is section-agnostic — spawn+flight expected to already work;
  only the pose was missing.

Fixes (all native-path):

1. **Detector/PDA on the avatar**: apply_equipped takes the detector field →
   ensure_detector (mesh in left hand); new `note_detector_section` sets a
   PDA flag ("pda" substring, same test ensure_detector's ePDA mapping uses),
   also set from the deferred drain. Pose: new CActor virtual
   `xrr_device_in_hands()` (default false) suppresses the xrr_relaxed overlay
   in g_SetAnimation, so the unarmed branch keeps m_torso[4] — the SAME
   two-handed device hold the local player's CPda branch selects in third
   person. Plain detectors deliberately stay relaxed (local third-person
   parity). Binocs pose via the weapon channel as before.
2. **Item-use**: handle_peer_anim widened to resolve_dummy_object;
   CXrrPeerAvatar::play_use_anim plays the wire motion through the actor's
   native one-shot torso mechanism (m_bAnimTorsoPlayed + PlayCycle +
   AnimTorsoPlayCallBack — the drop-animation path), ID_Cycle_Safe so clips
   missing from the actor OMF set silently skip. Use-item SOUND now plays for
   avatars (position/ID read off CGameObject). ASSET GAP: xrr_use_* clips
   exist only in the grafted proxy OMF — until they're grafted into the actor
   animation set (xRazom-anims pipeline, same follow-up as the _1 gait clips)
   the avatar plays sound only. Stalker-only PEER_ANIM motions (sleep_idle_0,
   guitar_0, …) intentionally skip.
3. **Throw pose**: CXrrPeerAvatar::drive_throw_pose = the proxy missile-state
   puppet minus the stalker torso call (eIdle → eThrow on the held CMissile,
   section-matched, slot-switch-in-flight guarded); called from
   apply_grenade_throw (peer receive) and the host branch of
   handle_player_grenade_throw (which previously animated proxies only).
   g_SetAnimation renders eThrow natively (all_attack_2 standing / fire_end
   moving); the state machine self-advances on the NPC motion_length path.
   Wind-up: FLAG_RELOAD edges now drive eThrowStart/eReady release-to-eIdle on
   the avatar (proxy apply_fire parity, native states only).
4. **CBolt::Throw mirror guard** (engine, Bolt.cpp): motion marks DO fire on
   the non-attached timer path, so puppets reach Throw(). CMissile::Throw
   early-outs for mirror-registry members (dummies included via
   register_player_dummy) but CBolt::Throw runs its own body FIRST —
   fake-missile respawn + m_thrown → eThrowEnd's PutNextToSlot/DestroyObject
   would fire on the observer's puppet (OnClient() is false here). Same
   one-line xrr_is_mirror_npc early-out at the top; also covers the proxy,
   which had this latent hazard whenever a bolt wind-up (eThrowStart spawns a
   fake missile via OnAnimationEnd) preceded the throw.

Known/accepted: eThrowStart's OnAnimationEnd still spawn_fake_missile()s on
puppets (proxy-era behavior, unmeasured — left alone). ~~ensure_torch's
fresh-spawn path is still CCustomMonster-gated so avatars get no torch~~
DONE 2026-07-10 (user-tested): gate widened CCustomMonster→CGameObject +
apply_equipped re-plumbed with torch_sec/torch_on → ensure_torch; teardown
seams audited, all already dummy-inclusive. Wire-neutral. See
docs/plans/xrr_avatar_torch_prompt.md for the full evidence trail.

Test 10 results: use-item ANIMATION LANDED (=> the grafted xrr_* clips DO
resolve on the avatar's outfit visuals — the sender's own models, same ones
the proxy displayed) but no prop; PDA/detector showed no pose (detector case
= plain pistol stance). Round 8b (awaiting test):

1. **XrrDeviceTorso is a CLIP SELECTOR, not a bone override** — the prompt's
   "do not port XrrDeviceTorso" assumption was wrong (the bone-override part
   of the proxy was the lean spine; memory said "detector arm =
   XrrDeviceTorso" misleadingly). It resolves grafted torso overlay clips:
   norm_torso_<pistol|knife|6>+detector_<action>_<n>, cr_torso_* crouch
   variants, norm_torso_pda_{idle,walk,run}_1, norm_torso_13_* binocs, plus
   draw/holster phase clips — pure IKinematicsAnimated lookups, zero stalker
   dependencies. Since test 10 proved grafted clips resolve on avatar
   visuals, the m_torso[4] approximation was replaced by adopting the SAME
   selector natively: CActor virtual `xrr_device_torso_motion(mstate,
   moving_idx)` (default invalid → vanilla untouched), consulted by
   g_SetAnimation after its torso selection (one-shot anims keep priority;
   climb excluded; invalid → vanilla fallback). CXrrPeerAvatar owns an
   XrrDeviceTorso; note_detector_section drives activate/deactivate
   (draw/holster phases included; binocs → deactivate, they pose natively via
   the weapon channel); the override maps native state to selector inputs
   (crouch bit → body, moving_idx → move, armed&&!safemode → Danger ⇔
   derive_player_flags, IsZoomed ⇔ Aim1, animation_slot ⇔ object_slot).
   The xrr_device_in_hands()/m_torso[4] round-8a mechanism was REVERTED.
2. **Use-item prop**: play_use_anim now takes flags/duration/item and rides
   the SHARED MirrorRegistry::ensure_prop pure-visual channel (the mirror-NPC
   vodka/guitar prop path, CGameObject-level) — attach on anim start, remove
   in UpdateCL at duration+250ms, flags 0x08 = cancel. Prop only attaches
   when the motion resolved (proxy parity).
3. **Detector mesh diagnostics**: whether the left-hand mesh attached in test
   10 is unknown (user reported animation only) — ensure_detector now logs
   section transitions + attach outcome (ogf/bone id), so a missing mesh is
   attributable next run.
4. **Use-anim stuck in last phase (test 10)**: the one-shot release relied on
   the blend end callback, but CBlend fires it ONLY for stop-at-end clips
   (animation_blend.h update_play/update_time — looped clips never end); the
   xrr_use_* clips are authored for the proxy's duration-driven script
   channel, so AnimTorsoPlayCallBack never cleared m_bAnimTorsoPlayed and
   g_SetAnimation held the pose forever. Fix = duration-based release, the
   same mechanism the proxy used (m_anim_deadline_ms → cancel_peer_anim):
   play_use_anim stores the motion + wire duration deadline (+200ms pad so a
   genuine stop-at-end callback wins when it exists); UpdateCL clears the
   hold at expiry — guarded on m_current_torso still being OUR motion so a
   drop anim's own hold is never stomped. Looped instrument anims stay alive
   via the sender's periodic re-sends re-arming the deadline.

Retest: PDA → browse pose (norm_torso_pda_*) + mesh in left hand; detector +
pistol → pistol+detector combo torso (norm_torso_pistol+detector_aim_1) with
left arm sweeping; detector + fists → 0+detector idle; draw/holster phase
plays on device toggle; consumable use → pose + item in hand for the
duration; grenade/bolt swing as per round-8 list; check the new
[xrRazom][detector] log lines if a mesh is still missing.

## Proxy-unhook inventory sweep (2026-07-09/10, rounds 1-2 — COMMITTED, user-tested)

Ran `xrr_proxy_unhook_prompt.md` as an 8-agent parallel workflow (one per
pattern family). Full findings + migration status:
`docs/plans/xrr_proxy_unhook_sweep_findings.md`. Summary: migrated 7 small
bucket-(a) gaps (dead `resolve_proxy()` deleted; `is_scoped()` simplified to
a single class-agnostic helper covering both classes; peer safemode/strapped
Lua accessors migrated, `FLAG_STRAPPED` now consumed by the avatar; AFK-push
detector migrated; stale doc/include cleanup; the `xrr_patch_common.script`
scoped-`IsStalker` swap widened to also recognize `clsid.xrr_avatar`, additive
and provably necessary per a static trace of vanilla `IsStalker`'s hardcoded
clsid list). Investigated and **downgraded 4 items the sweep initially
flagged as live regressions** after tracing the actual call chains — none of
them were bugs (see the findings doc for each: the `xrr_on_entity_die`
CActor-bail, the `EmitJoinSync` section-prefix check, the PDA ranking-loop
comment, `xrr_player_lean.cpp`'s aim-pitch gate). Confirmed and recorded the
full bucket-(b) Stage-4 deletion list (not deleted yet — deletion is its own
step, see below). Round 1 COMMITTED: af6b49803 (code) + 9cdc9fc47 (docs).
**User-tested and confirmed (2026-07-10): the `IsStalker` widen works
in-game** — hostile heli engages an avatar peer, anomaly zones still
trigger under an avatar, nearby AI reacts to the avatar's gunfire/hits.

**Round 2 (2026-07-09/10, user-directed, COMMITTED 95271cb22 + docs 01de4d566,
user-tested):** the full-body
script-anim gap (guitar/harmonica/eat/sleep/dinamit — `xrr_peer_anim.cpp`,
previously "accepted gap") is now CLOSED, not deferred. New `CActor` virtual
`xrr_full_body_motion()` (mirrors `xrr_device_torso_motion`'s pattern)
consulted at the top of `g_SetAnimation`: when valid, presets
`M_legs = M_torso = M_head` to the same clip — the identical mechanism
vanilla already uses for missile-throw states, not a new invention. Every
downstream selection block that could clobber it is guarded on
`!M_full.valid()`. `CXrrPeerAvatar::play_use_anim` now branches on the
motion's `bone_or_part` exactly like the proxy did. `xrr_peer_anim.cpp` is
now fully superseded (safe to delete at Stage 4, no functional gap left).
Full writeup: `docs/plans/xrr_proxy_unhook_sweep_findings.md`'s "Closed since
round 1" section. Separately confirmed with the user: the strapped-weapon
back-sling visual gap (no visible strapped weapon on either the proxy or the
avatar) is a pre-existing, already-documented limitation — not something
this round introduced or was asked to fix; the `xrr_weapon_strapped()`
accessor added in round 1 is Lua-bookkeeping only (NPC greet reactions), not
a visual. Stage-3 candidate via `CWeapon::strapped_mode` if ever scheduled.

**Torso aim-snap bug (2026-07-09/10) — repro found, hypothesis identified,
diagnostic logging added (uncommitted).** Occasionally an observed peer's
torso snaps to aim in a direction that doesn't match where that peer is
actually looking. Not a rounds-1-2 regression. User's repro (2026-07-10):
peer is stationary and does a few full 360° camera turns in one direction —
**snapping starts partway through/after that, into seemingly random
directions, and persists even after the peer stops turning.** That last part
(persists without new input) rules out a one-off wrong-direction
interpolation snap (which would self-correct on the next good packet) and
rules out the shared-static `cam_yaw_prev`/`cam_pitch_prev` bug class
(already gated behind `xrr_is_player_dummy` in `ActorCameras.cpp` since
round 7 — checked, not this).

**Root-caused via `[xrRazom][DIAG-torso]` logging (2026-07-09 repro,
`MARK_peer_starts rotating` window), original "stale `IStart`" hypothesis
above was WRONG in its specifics but pointed at the right neighborhood.**
The logs show `IStart.o_torso.yaw` *is* being refreshed and stays bounded
(e.g. `170.2°`, `209.4°`, `241.3°`, ... — normalized, tracking slowly via
`PH_B_CrPr`'s `angle_normalize`). But `IEnd.o_torso.yaw` — fed straight from
the wire — is unbounded and keeps climbing past multiples of 360°
(`-478.7°`, `-510.6°`, `-531.2°`, `-549.8°`, ...). The smoking gun: at the
snap, `IStart=170.2°` and `IEnd=-549.8°` — and `-549.8 mod 360 = 170.2`,
i.e. **they're the exact same physical angle**, just 2 full turns apart in
raw representation. `angle_lerp(A, B, f)` (`xrCore/vector.h:277`) only
corrects a single ±2π wrap:
```cpp
float diff = B - A;
if (diff > PI) diff -= PI_MUL_2;
else if (diff < -PI) diff += PI_MUL_2;
```
A ~720° (4π) difference collapses to only ~360° (2π) after one correction —
still way outside `[-π,π]` — leaving a large near-multiple-of-360° residual
that gets swept across every render frame at whatever `f` lands on. Multiple
distinct jump magnitudes logged within the *same* interpolation bracket
(identical `IStart`/`IEnd`, different `t`) confirm this residual sits right
at a numerically unstable boundary (float jitter flips the effective
direction call to call).

**Traced to source**: `CXrrPeerAvatar::apply_player_state`
(`xrr_peer_avatar.cpp:94`, pre-fix) wrote the sender's raw camera-yaw
accumulator straight into `N.o_torso.yaw` unnormalized:
`N.o_torso.yaw = (mask & AI_AIM) ? -torso_yaw : unaffected_r_torso.yaw;`.
`torso_yaw` is `CameraFirstEye::Move()`'s raw `yaw` member, which by design
never wraps (normal mouselook needs unbounded accumulation) — so a peer
spinning the camera in one direction for a few 360°s ships an ever-growing
wire value while `IStart` stays normalized elsewhere, and the two
representations drift apart by whole multiples of 2π.

**Fix (shipped, `xrr_peer_avatar.cpp:94`)**: normalize the wire value at the
write site — `angle_normalize_signed(-torso_yaw)` instead of `-torso_yaw` —
so `IEnd` always stays in the same bounded domain `IStart` uses. This is a
local, wire-neutral, one-line fix; no protocol change, no touch to
`PH_B_CrPr`/interpolation machinery/the sender. Diagnostic logging
(`make_Interpolation` override + the `apply_player_state` AI_AIM probe) has
been stripped now that the root cause is confirmed. **Awaiting user
build + in-game re-repro to confirm the fix.**

## Stage 4 EXECUTED (2026-07-10) — CProxyStalker unhooked

User confirmed the full checklist verified in-game (join both directions,
locomotion/aim/fire/reload/GL/grenade/bolt/detector/PDA/use-anims,
death+ragdoll, save/load ignores avatar, level transition, solo untouched).
Ran the unhook sequence from `xrr_proxy_unhook_prompt.md` in full, uncommitted:

1. **Flag removal**: `[xrrazom] avatar_use_actor_class` removed from
   `mod_system_xrr_proxy.ltx`; `proxy_section_for_faction`
   (`xrr_peer_proxy.cpp`) now unconditionally returns the avatar section
   (dead `avatar_class_enabled()` reader + per-faction proxy whitelist
   deleted). No behavior change vs. already-tested state (the flag was
   already `true`) — user directed skipping a separate test pass for this
   step given the lack of any actual behavior change.
2. **Bucket-(b) deletion**: 38 files touched, +225/-2540 lines. Deleted
   whole: `xrr_proxy_stalker.cpp/.h`, `xrr_proxy_anim.cpp/.h`,
   `xrr_remote_phys_sync.cpp/.h`, `xrr_peer_anim.cpp`. Removed the
   `CProxyStalker` dual-dispatch branches from every `xrr_rpc_player_sync.cpp`
   handler (now avatar-only), the factory row + `CLSID_AI_PROXY_STALKER`,
   the proxy LTX sections (all 14 per-faction + base/fallback), the dead
   `is_proxy_player()`/`get_remote_velocity()` virtuals on `CAI_Stalker` and
   their call sites (`ai_stalker.cpp`'s velocity-feed block now always takes
   the NET-sample-delta path — was already the only reachable path for real
   NPC mirrors), `xrr_AllocateMpActorCharacter` (PHMovementControl, dead —
   its only caller was `CProxyStalker::_construct`), the
   `xrr_proxy_drive_body_anim` engine-bridge hook + its
   `stalker_animation_manager_update.cpp` call site, `PROXY_CLSID` from the
   Lua `IsStalker` swap (kept `AVATAR_CLSID`), and the now-fully-dead
   `is_proxy_player()` call sites in `relation_registry_actions.cpp` /
   `xrr_relation_sync.cpp` (verified harmless before removal — see the sweep
   findings doc). `player/xrr_player_lean.cpp` was kept (shared with NPC
   mirrors) but stripped of its `CProxyStalker`-only pitch-bend gate (dead
   weight — the cast could never succeed for a real NPC mirror either, so
   this was a no-op removal for mirrors); its now-100%-dead call site inside
   `register_player_dummy` (`xrr_net_manager.cpp`) was also removed (a
   `CXrrPeerAvatar` always fails the `CCustomMonster` cast inside it).
   **User-flagged follow-up, same pass**: since the file is NPC-mirror-only
   now (no player/avatar involvement left at all), it was moved + renamed
   `player/xrr_player_lean.cpp/.h` → `mirror/xrr_mirror_lean.cpp/.h`,
   functions `xrr_install_player_lean`/`xrr_invalidate_player_lean` →
   `xrr_install_mirror_lean`/`xrr_invalidate_mirror_lean`, all 4 call sites
   updated (`xrr_mirror_apply.cpp`, `xrr_mirror_registry.cpp` ×3), vcxproj +
   filters updated to match. `xrr_proxy_player.omf` and
   `player/xrr_peer_proxy.cpp` were NOT touched — confirmed shared/
   avatar-owned, not proxy-only.
3. Comment wording updated throughout the touched files to stop describing
   `CProxyStalker` in the present tense; historical/comparative mentions
   ("the spawn half of `CProxyStalker::apply_grenade_throw`") were kept —
   accurate context, not live references. Full detail:
   `docs/plans/xrr_proxy_unhook_sweep_findings.md`'s Stage-4 section.

**Deliberately left alone**: ~150 Lua `proxy`-named variables/functions
across the other 13 scripts (already ID-based/class-agnostic per the round-1
sweep) — pure cosmetics, real typo risk, zero functional gain. The
`xrr_peer_anim.cpp`-adjacent full-body gesture migration and the strapped-
weapon visual gap are covered in the round-2 note above, not repeated here.

**Round 3 (2026-07-10, user-directed, uncommitted): dead `xrr_is_player_dummy`
special-cases cleaned up in `ai_stalker.cpp`/`ai_stalker_fire.cpp`/
`CustomMonster_inline.h`.** User caught that `if (!xrr_is_player_dummy(ID()))`
inside `CAI_Stalker::UpdateCL` can never be false anymore — not just that
specific line, but the reasoning generalizes to the whole method (and to
`CAI_Stalker::Hit` and `CCustomMonster::invulnerable`): these are methods on
`CCustomMonster`/`CAI_Stalker`, a hierarchy `CXrrPeerAvatar` (`CActorMP`-derived)
shares no inheritance with at all. `this` inside these methods is always a
genuine `CAI_Stalker`/`CCustomMonster` instance, so `xrr_is_player_dummy(ID())`
— a pure ID-registry lookup with no class awareness — can only be true if a
real mirror/NPC's own ID coincided with the currently-registered player-dummy
ID, which is now impossible in steady state (the registered dummy is always a
different object, the avatar, at a different ID; `release_player_dummy` clears
the registry entry synchronously on disconnect, no lagged cleanup). Simplified
6 sites in `ai_stalker.cpp` (`UpdateCL`'s entry gate, the two
mirror-vs-not-yet-alive gates, the XFORM/velocity/position drive block, the
sight-manager gate), 1 in `ai_stalker_fire.cpp` (`CAI_Stalker::Hit`'s mirror
relay gate), 1 in `CustomMonster_inline.h` (`CCustomMonster::invulnerable`).
`entity_alive.cpp` checked — zero `xrr_is_player_dummy` sites there, nothing
to do. Deliberately NOT swept: `ActorCameras.cpp`, `GameObject.cpp`,
`HudItem.cpp`, `Weapon.cpp`, and the monster-ability files
(`burer.cpp`, `psy_dog.cpp`, `pseudo_gigant.cpp`,
`bloodsucker_vampire_*_inline.h`, `monster_enemy_manager.cpp`) — those are
either `CActor`-side code where the avatar genuinely IS reachable (the
`ParentIsLocalActor` family) or Stage-2 identity-regate territory from a prior
session, not the same dead-condition pattern. Braces verified balanced on all
3 touched files.

**Not yet done (final sweep remainder)**: MEMORY.md index refresh, and the
still-open items already listed above (torso aim-snap investigation, AFK
push architectural question). Everything else in the original plan's Stage 4
checklist is complete.

## Behavior-gate parity sweep (2026-07-10) — `xrr_proxy_behavior_gate_prompt.md`

Ran the read-then-triage sweep: every conditional gate on stance/mental-state/
safemode/zoom/crouch/moving/danger in the pre-deletion `xrr_proxy_anim.cpp`/
`xrr_player_lean.cpp` (via `git show 2e502eaac^:...`), cross-checked against
the current native path (`ActorAnimation.cpp`, `Actor.h`'s `xrr_*` hooks,
`xrr_peer_avatar.cpp/.h`, `xrr_device_torso.cpp`).

**(a) preserved correctly**: roll (Q/E lean) and head-pitch ungated in both
eras; relaxed unarmed/safemode posture (legs + torso overlay + gait swap)
correctly ported into native `xrr_relaxed`, same clip-naming and exclusion
list; layer-priority ordering (use-item overlay > full-body gesture >
device-torso > weapon/missile/artefact/pda > defaults) matches; zoom-aiming
gait speed natively driven via `IsZoomed()`; device-torso mental state
(Danger/Free) is actually *improved* over the proxy, which was pinned Danger
always.

**(c) intentionally dropped, already documented**: crouched relaxed idle
(round-4 decision, `xrr_relaxed` is unconditionally false off-normal-stance);
strapped-weapon relaxed posture (folds into the already-accepted Stage-3
back-sling visual gap).

**(b) one candidate, not acted on**: `xrr_relaxed` (`ActorAnimation.cpp:408`)
doesn't consult `XrrDeviceTorso.type`/`is_active()` the way the proxy's
`relaxed_posture` did — PDA-held legs stay ready-stance instead of relaxing,
and detector-held-with-otherwise-empty-hands legs relax instead of staying
ready. **User checked in-game (2026-07-10) and does not observe this as an
issue** — left as-is, no fix implemented. Sweep closed; no code changes from
this session.

## Peer-dummy guard revalidation + fix pass (2026-07-09/10) — Tiers 1–4 SHIPPED

Executed `xrr_peer_dummy_guard_revalidation_prompt.md` against
`xrr_peer_dummy_guard_audit_findings.md`, re-verifying every claim against live
source before acting. User-tested in-game, committed as 9 independent
`fix(avatar):` commits (0d52636f2 bloodsucker, aca6928e1 burer gravi,
6ac5a49d3 pseudogigant, f716dd3a5 controller psy-shock + stamina relay,
68762f485 HUD-eviction cluster, 19ab52624 no-ammo trio, d7520270f poltergeist
detection, 6aaa2fb54 burer shield, 5b5079c72 dog jump + e6aabdcce anomaly
guard).

**One audit claim refuted during re-verification:** `base_monster_feel.cpp:114`
is NOT a gap — its FX block has been gated `pEntityNC == Actor()` since the
original Anomaly import (vanilla identity check; confirmed via `git log -S`).
No change made there; the peer-feedback residue is doc-104 FX-parity territory.

Fix shapes, all following the established patterns:
- **Identity gates** (`enemy == Actor()` / `pA == Actor()`): bloodsucker
  `check_start_conditions` (kills the host input/HUD/inventory hijack on a
  peer-targeted bite — `xrr_find_nearest_proxy`'s strict-`<` can never re-find
  the victim itself, so the "self-healing" theory was wrong), burer
  `StartGraviPrepare` (un-shadows the ME_GRAVI_PREPARE else-if), pseudogigant
  `on_threaten_execute` (peer already covered by ME_STOMP_HIT + nearest-loop
  hit), controller `control_hit`.
- **New MONSTER_ABILITY_EFFECT sub-bytes, wire-neutral** (no XrrMsgType slot,
  no proto bump): `ME_CONTROL_HIT` 0x0E (psy-shock cam/PP/head-sound replayed
  on the victim peer, params read off the local controller mirror via new
  public `CController::xrr_control_hit_effector()/xrr_control_hit_sound()`
  accessors) and `ME_CONTROL_POWER_HIT` 0x0F (param1 = m_stamina_hit; peer
  replays PowerHit + drop-on-exhaust against its own actor, own GodMode
  check).
- **`ParentIsLocalActor` conversions**: CustomDevice (attach +
  pda_display_factor), PDA (OnStateSwitch/OnMoveToRuck early-returns),
  Flashlight/flare (attach), WeaponMagazined `TryReload` +
  WeaponShotgun/WeaponAutomaticShotgun `switch2_AddCartgidge` (the no-ammo
  landmine the reload-channel fix had routed around). detach_item left
  ungated — self-identity-checking no-op once attach is gated.
- **`xrr_is_player_dummy` OR-branches**: poltergeist `Hit` (dummy hit maxes
  `m_current_detection_level`; `m_det_proxy` only when shooter ==
  `m_last_threat_id` so the flash rides the existing per-peer stream;
  `m_det_local` stays host-only), burer shield via new
  `xrr_dummy_is_reloading_weapon` helper (body in burer.cpp keeps the template
  header's includes unchanged), dog `can_use_agressive_jump`.
- **Lua**: `xrr_patch_anomalies` host_dyn 15m defer-enable guard now uses
  `xrr_patch_meet.nearest_player_dist_sqr` (promoted local → module-level for
  cross-script reuse), squared-distance compare.

Not acted on: the findings doc's "Uncertain" section (per prompt) and its
"Dead / vestigial" cleanup candidates (harmless redundancy, no behavior
change to buy).

## Stage 0 implementation notes (2026-07-08)

- Class: `CXrrPeerAvatar : CActorMP` (`xrRazom/player/xrr_peer_avatar.h/.cpp`).
  Server entity = stock `CSE_ALifeCreatureActor` (open decision resolved — the
  factory pairs it exactly like vanilla single's actor row; no custom CSE
  needed). CLSID `XRRAVATR`, script clsid `"xrr_avatar"`, registered next to
  the proxy row in `object_factory_register.cpp`.
- net_Spawn force-strips `M_SPAWN_OBJECT_ASPLAYER` (structural invariant) and
  removes the two `actor_location` PDA spots post-spawn. `cam_Set` pins
  `eacLookAt`. `net_Export/net_Import/net_Relevant/OnEvent` route past CActorMP
  to CActor (our CSE speaks CActor's UPDATE format; MP booster path dead).
- Section `[xrr_avatar]:actor` with `script_binding = xrr_core.bind_avatar` —
  a deliberate Lua no-op (empty value would feed "" to CScriptBinder's functor
  lookup → error per spawn; bind_stalker would clobber db.actor).
- Switch: `[xrrazom] avatar_use_actor_class` (LTX → config fingerprint) read
  once by `proxy_section_for_faction` — single choke point confirmed; the
  section name travels in the online bulk / ENTITY_ONLINE, so the class choice
  is host-dictated on the wire (second open decision resolved).
- **Two exclusivity inversions found and fixed** (the doc-104 pattern, in our
  own code): `emit_join_sync_to` and `xrr_on_object_net_spawn` both skipped
  ALL `CActor`-derived objects before their player-dummy branch and then
  required `CCustomMonster`/`CAI_Stalker` casts — an avatar would never have
  been announced to peers at all. Dummy handling now runs FIRST, keyed on
  ID-based `is_player_dummy` + section, reading via `CGameObject` +
  `CInventoryOwner` (class-agnostic).
- `resolve_proxy` (PLAYER_STATE et al.) silenced for avatar targets — null by
  design until Stage 1.
- Known Stage 0 gaps (accepted): avatar takes LOCAL damage (proxy's
  `set_invulnerable_direct` is CCustomMonster-only; if locally killed,
  `xrr_on_entity_die` bails on the CActor check — no corrupt broadcast, but
  keep checkpoint tests peaceful). PLAYER_STATE/EQUIPPED/anim not applied
  (T-pose expected). `xrr_peer_anchors` may not see avatar dummies (verify in
  Stage 1). Peer-side `set_invulnerable_direct` shielding skipped (same
  CCustomMonster reason) — Stage 1 must add the CActor equivalent.
- Checkpoint 0 test: (a) flag OFF both installs → full co-op regression
  unchanged; (b) flag ON both installs → peer joins, both sides log
  `PlayerDummySpawn`/`Spawned peer proxy ... section=xrr_avatar`, an
  actor-visual body appears (T-pose/static acceptable), no CTD, solo untouched.

## Why

CProxyStalker hand-replicates machinery the engine already runs for a remote player:
`XrrProxyActorAnim::drive()` is a verbatim port of `CActor::g_SetAnimation`
(`xrr_proxy_anim.cpp:140`), spine lean/pitch is hand-driven via `CBoneInstance`
overrides, the detector arm needed `XrrDeviceTorso`, and position smoothing is our
own — while `CActorMP` was purpose-built to render a remote player. Per the project's
own vanilla-alignment principle, the proxy is the reinvention.

2026-07-08 spike (two read-only agent sweeps) established viability in THIS fork:

1. **The anim/interp machinery is alive, not MP-dead.** Zero `IsGameTypeSingle`
   gates on it. MP guards are `Local() && OnClient()`, and `OnClient()` is hard-false
   in our SP sessions (local Server exists, `Level.cpp:1764`) → the remote-actor
   branches are the *default-taken* paths:
   - `shedule_Update` else-branch (`Actor.cpp:1904→1918`) runs
     `make_Interpolation → g_sv_Orientate → g_Physics → g_SetAnimation(mstate_real)`
     for any actor that is not `CurrentControlEntity` and has a fed `NET` buffer.
   - Interpolation spline: `make_Interpolation` / `CalculateInterpolationParams`
     (`Actor_Network.cpp:1244/1073`), armed by `m_bInterpolate` +
     `AddObject_To_Objects4CrPr`.
   - network→`mstate_real` path exists (`Actor_Network.cpp:1255/1068`); no input needed.
   - `CActorMP::net_Import` core (`actor_mp_client_import.cpp:11-106`) is a
     transport-agnostic snapshot apply; only its `NET_Packet` shell,
     `GetPlayerByGameID`, and `GEG_PLAYER_USE_BOOSTER` event bits are MP-stack-bound.
   - ONE render gate: `CActorMP::cam_Set` pins `cam_active = eacFirstEye`
     (`actor_mp_client.cpp:39-49`) which routes `renderable_Render` into the
     first-person branch; must override so the third-person branch
     (`Actor.cpp:2266`) is taken.

2. **The one-actor assumption is 23/24 gateable** via one master decision: do NOT set
   `M_SPAWN_OBJECT_ASPLAYER` on the avatar CSE. `g_actor` (`Actor_Network.cpp:532`),
   `SetControlEntity/SetEntity` (`Level_network_spawn.cpp:138-159`), and the alife
   graph actor (`alife_graph_registry.cpp:55-62`) all key on it. Plus:
   `flCanSave=FALSE` covers save/load (no actor-only disk path exists); a new CLSID +
   new script-clsid string means Lua `clsid.actor` checks don't match; `script_binding`
   is a free per-section choice.

3. **The ONE structural cost is our own monster-ability layer**: ~6 monster classes /
   ~15 sites use `smart_cast<CActor*>(enemy)` as the local-player-vs-proxy
   discriminator, routing effects to local `Actor()->Cameras()` / `HUD()` vs
   `xrr_send_monster_ability_effect`. A CActor-derived avatar flips the cast:
   monster attacks peer → HOST gets the psy blur / grab camera, peer client is never
   told. Known sites: `controller.cpp:427-436`, `controller_psy_hit.cpp:326-344,
   177, 428, 530`, `burer.cpp:365, 444-455, 471`,
   `bloodsucker_vampire_execute_inline.h:34, 61, 143, 193, 223-228`,
   `pseudo_gigant.cpp:389`, `psy_dog.cpp:330`. Fix pattern: local branch becomes
   identity (`pA && pA == Actor()`), forwarding branch keys on
   `xrr_is_player_dummy(id)` as today (ID-based → survives the class change).

Mitigation baseline: `xrr_is_player_dummy(id)` / `xrr_is_mirror_npc(id)` are ID-based,
so the bulk of existing gates survive. Only sites assuming "is-CActor" and "is-proxy"
are mutually exclusive invert.

## Guiding constraints

- **Never port proxy adaptations onto the avatar** (user rule, 2026-07-08). The
  proxy's CRemotePhysSync, XrrProxyActorAnim, xrr_player_lean bone overrides
  and weapon puppets (apply_strap_transition / apply_weapon_state) exist ONLY
  because a stalker lacks native player machinery. The avatar HAS the native
  machinery — fixes must make the vanilla path run (arm a gate, correct a
  discriminator), never re-implement or copy the proxy's adapted version. If an
  avatar fix starts looking like a port of a proxy subsystem, stop — that's the
  architectural mismatch smell pointed at ourselves.

- **Coexistence, not replacement.** CProxyStalker stays fully functional behind a
  flag until Stage 4. Every stage is A/B-testable against the working baseline; the
  rollback story is always "flip the flag".
- **Wire-neutral where possible.** Reuse the existing PLAYER_STATE / AiStateMask /
  PLAYER_EQUIPPED stream. New XrrMsgType slots only if a stage proves one necessary.
- **Never set `M_SPAWN_OBJECT_ASPLAYER`** on the avatar CSE. `flCanSave=FALSE` always.
- **User builds and tests in-game; no commits without explicit instruction.** Each
  stage ends at a testable checkpoint.
- Local actor must spawn (and claim alife ID 0) before any avatar spawns — the
  ID=0 assignment in `alife_simulator_base.cpp:207` is first-actor-classed-CSE wins.
  Join flow already guarantees this ordering; assert it anyway.

## Stage 0 — Scaffolding (no behavior change when flag off)

1. **Class pair**: `CXrrPeerAvatar : public CActorMP` (client) — overriding
   `cam_Set` (non-eacFirstEye), `OnEvent` (drop `GEG_PLAYER_USE_BOOSTER` MP path),
   `Die` (route through our death sync, mirror what CProxyStalker::apply_death does),
   `net_Spawn` (skip ASPLAYER-dependent bits; assert flag absent) — plus a server
   entity derived from `CSE_ALifeCreatureActor` (NOT `CSE_ActorMP` unless its extra
   state is needed; decide when reading both). New CLSID (e.g. `XRRAVATR`), factory
   registration next to line 260 of `object_factory_register.cpp`, script clsid
   string `"xrr_avatar"` (deliberately ≠ `"actor"`).
2. **Config section** `xrr_avatar` in `configs/mod_system_xrr_proxy.ltx` (same file
   as the proxy profile): `class = XRRAVATR`, visual, no `script_binding` initially
   (decide in Stage 1 whether a thin binder is needed).
3. **Spawn-path switch**: single choke point in the code that today picks section
   `proxy_stalker` (host proxy spawn + peer-side player mirror spawn —
   `xrr_player_manager.*` / spawn RPC path). Flag `xrr_avatar_class` read from LTX
   (not MCM): LTX participates in the config fingerprint CRC, so host/peer mismatch
   is auto-rejected at HELLO — no protocol change needed. Verify the player spawn
   RPC carries the section name (expected → peer spawns whatever host says; then the
   LTX flag only matters host-side and fingerprint enforcement is belt-and-braces).
4. **Registry neutrality**: `register_player_dummy` / `release_player_dummy`,
   `xrr_is_player_dummy`, PeerDb keying are by netid/local-id — confirm no
   `CProxyStalker*` typed pointers leak through `xrr_player_manager` /
   `xrr_proxy_stalker` interfaces; where they do, lift to a minimal common interface
   or `CGameObject*` + predicate.

**Checkpoint 0**: builds; flag off → byte-for-byte current behavior (proxy spawns,
co-op session normal). Flag on → avatar section spawns and *doesn't crash* (may be
T-posed/static). No commit before user confirms baseline unaffected.

## Stage 1 — MVP: base mirroring (a working avatar on host and peer)

Feed the native machinery from the existing PLAYER_STATE stream:

1. **State application**: adapt the `CActorMP::net_Import` fan-out — fill an
   `actor_mp_state`-shaped snapshot (pos/quat/vel, model yaw, cam yaw/pitch,
   health, `inventory_active_slot`, `body_state_flags` = mstate) from PLAYER_STATE
   deltas, then reuse `process_packet`/`postprocess_packet` (push `NET`/`NET_A`, set
   `m_bInterpolate`, `AddObject_To_Objects4CrPr`). Prefer calling the existing
   functions over copying bodies. PLAYER_LEAN → native lean mstate bits;
   PLAYER_SHOTS replay unchanged (ID-keyed).
2. **mstate mapping**: our AiStateMask movement bits → `mcAnyMove` mask semantics
   (fwd/back/strafe/crouch/sprint/jump/land). This replaces `XrrProxyActorAnim`
   entirely for the avatar path (do not port it).
3. **Visual**: `PLAYER_EQUIPPED` visual name → `ChangeVisual` (which also kicks one
   `g_SetAnimation` — `Actor_Network.cpp:918`). Torso twist comes free via
   `r_torso` bone callbacks once orientation is fed.
4. **Weapon in hands**: inventory + active-slot application (existing equipped-sync
   channel; `inventory_active_slot` in the snapshot drives native slot switch —
   this is the vanilla-aligned replacement for force-place logic).
5. **Hit/health/death**: existing relay paths are ID-keyed
   (`xrr_send_peer_npc_hit` / `xrr_relay_npc_hit_to_peer`, misfire early-outs) —
   verify they fire for the avatar; death → ragdoll via overridden `Die`.
6. **Non-goals for MVP (accepted-broken, tracked)**: monster special abilities
   misroute (Stage 2), relations/goodwill/faction/reputation unmeasured (Stage 2),
   dialogs/trade/wounded-help vs avatar (Stage 3), disguise/FDDA/detector arm
   (Stage 3).

**Checkpoint 1 (MVP exit criteria, in-game A/B vs proxy)**: two-player session; each
side sees the other as the avatar; walks/runs/sprints/crouches/jumps with native
animation; smooth interpolation at rest and under packet loss; correct weapon in
hands and aim pose; hits register both directions; death ragdolls; save/load ignores
the avatar; no HUD/input/camera theft on either side; solo game (session inactive)
untouched.

## Stage 2 — Main issues (measure, then fix, one commit each)

1. **Monster-ability identity re-gate** (the known structural item — do first, it's
   a silent cross-client misroute): all ~15 sites → local branch `pA == Actor()`,
   proxy/avatar branch unchanged (`xrr_is_player_dummy`). Test: controller psy-hit,
   burer grab/gravi, bloodsucker vampire, gigant stomp, psy-dog phantoms — each
   targeting (a) host, (b) peer avatar; effect must land on the targeted client only.
2. **Exclusivity audit of our own code**: sweep xrRazom C++ + `xrr_patch_*.script`
   for the same inverted assumption — places testing `smart_cast<CActor*>` /
   `IsActor(obj)` / `clsid.actor` where "true" implied "the local player" and proxy
   was handled in an else-branch. Also vanilla-script surface: `IsActor` in dialogs,
   xr_logic, feel_touch users. Fix pattern identical (identity or
   `xrr_is_player_dummy`). New script-clsid means Lua `clsid.actor` comparisons stay
   false for avatars — each audit hit decides deliberately whether false is desired.
3. **Relations / goodwill / faction / reputation — measure first** (user decision:
   fix in follow-up commits as measured, not speculatively). The avatar leaves the
   stalker relation registry that the goodwill fixes (361ea50a / 3480c054,
   RELATION_SYNC) were built on. In-game measurements: kill-penalty attribution when
   peer kills friendly/enemy NPC, personal goodwill display both sides, community
   hostility toward avatar, companion behavior. Fix each divergence in its own
   commit against the RELATION_SYNC channel.
4. **Quest/story interactions — measure**: quest NPCs' reaction to avatar presence
   (meet manager, `actor_dialogs`), condlist checks that now see a second
   actor-classed object, story restrictor `feel_touch` on avatar. The condlist
   proximity/info-race machinery (xrr_condlist_proximity,
   xrr_suppress_condlist_info_sync) is position-based, not class-based — expect
   neutral, verify.
5. **NPC perception sanity**: enemy_manager / danger / memory now `smart_cast`
   avatar as actor (mostly desired — player-grade threat handling). Verify combat
   vs avatar, and check the three stalker-anomaly gates (engine flags + Lua
   IsStalker) — the proxy bypassed them; the avatar takes the actor path. Decide
   per gate whether that's correct.

**Checkpoint 2**: monster abilities route correctly; audit list closed; measured
relation/quest divergences enumerated in this doc with fix commits linked.

## Stage 3 — Subsystem migrations (native path replaces proxy hack, one at a time)

Order by payoff/risk; each keeps the proxy path working (flag off) until Stage 4:

1. Lean/pitch: native `r_torso` + `NET_Last.o_torso` replaces `CBoneInstance`
   spine overrides.
2. Detector arm: actor's native detector/device handling replaces `XrrDeviceTorso`.
3. FDDA/consumable use anims: actor item-use path replaces eating-NPC mirroring
   (2111d12c) where applicable.
4. Disguise v1/v2: re-validate on avatar (outfit visual = `ChangeVisual`, may
   simplify).
5. Trade/container/PDA/wounded-help delegation flows vs avatar identity
   (GetPeerLocalIdByConn and friends — ID-based, expect low churn; verify).
6. Upgrades/addons on avatar-held weapons (InitAddons rule; snapshot baking from
   send-to fix).
7. Join/leave lifecycle: join-bulk exclusions (PDA weapon-channel leak's 5
   exclusion sites), transition-as-fresh-join, PeerDb persistence — re-run the
   full lifecycle test suite with avatars.

**Checkpoint 3**: feature parity with proxy path per the co-op regression list;
peer sessions run avatar-only for daily testing.

## Stage 4 — Cleanup and retirement

1. Delete `XrrProxyActorAnim` (the `g_SetAnimation` copy), bone-override lean code,
   `XrrDeviceTorso`, proxy-only OMF graft pipeline (keep source assets in
   xRazom-anims/ archive), CProxyStalker class + factory row + `proxy_stalker`
   section.
2. Remove the `xrr_avatar_class` flag (avatar becomes the only path); final sweep
   for dead `xrr_is_player_dummy` special-cases that native behavior obsoleted.
3. Docs + memory update; bump protocol version if any wire shape changed en route
   (target: it didn't).

**Checkpoint 4**: full regression pass; single avatar implementation; net code
deletion (expected large negative diff).

## Open decisions (resolve at the marked stage)

- Stage 0: derive server entity from `CSE_ALifeCreatureActor` vs `CSE_ActorMP`
  (read both; pick the minimal one that satisfies `CActor::net_Spawn` parsing).
- Stage 0: does the player spawn RPC carry the section name (host-dictates-class),
  or is the section chosen locally on the peer (then the LTX flag + fingerprint is
  the consistency mechanism)?
- Stage 1: does the avatar need a Lua binder at all (`script_binding`), or does the
  C++ class + existing callbacks suffice? Default: no binder.
- Stage 2: which stalker-anomaly gates should apply to the avatar (actor-like:
  triggers anomalies; proxy-like: bypasses)? Likely actor-like = desired.
- Stage 3: does `CheckForMisfire` early-out stay (avatar still profile-less) or
  does the avatar get a minimal profile? Default: early-out stays.

## Risks

- Unknown unknowns in actor-coupled subsystems the census graded "benign"
  (per-instance news registry, statistics mgr, `cam_Update` cost) — watch logs for
  actor-assert patterns during MVP testing.
- `AddMapLocation("actor_location", ID())` fires for any actor spawn
  (`Actor_Network.cpp:703`) — duplicate "you are here" marker; gate or keep
  deliberately (may be a free peer marker).
- Relation registry exit (Stage 2.3) is the least-mapped area — budget real
  measurement time there.
- MT/GAMMA branches: pivot lands on develop lineage; develop-gamma merge gets the
  cat-a/cat-b audit treatment per the merge rule.
