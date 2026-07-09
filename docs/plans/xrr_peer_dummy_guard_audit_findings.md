# Peer-dummy guard audit — findings

*2026-07-09/10. Produced by a 7-agent workflow (6 parallel domain audits + 1 synthesis) over the surviving
`xrr_is_player_dummy` / `CHudItem::ParentIsLocalActor` / Lua `IsPlayerDummy` / `db.actor` predicates, run after
Stage 4 (CProxyStalker deletion, `2e502eaac`) and the round-3/behavior-gate sweeps already recorded in
`xrr_actor_avatar_pivot.md` and `xrr_proxy_unhook_sweep_findings.md`. ~1.2M tokens, ~520 tool calls across two
runs.*

**Methodology note (read before trusting "confirmed" claims elsewhere in this repo):** the first run's
monster-AI agent burned 68 tool calls and 215K tokens, then returned literal placeholder output
(`"file":"a.cpp","site":"test"`) instead of real findings — a silent failure that would have looked like a
clean, thorough audit if not caught. It was caught only because the raw per-agent JSON was inspected, not just
the synthesis prose. Re-ran with a strengthened anti-placeholder instruction; the other five agents replayed
from cache untouched. Lesson for future sweeps of this shape: spot-check raw agent output, not just the
summary — a confidently-worded synthesis can rest on a hollow sub-report.

## Why this doc exists

Two developer hypotheses about which `xrr_is_player_dummy`-style guards remain justified now that the peer
avatar is `CXrrPeerAvatar` (a real `CActorMP`/`CActor` subtype) rather than `CProxyStalker` (a `CAI_Stalker`
subtype, deleted at Stage 4):

- **(a)** Guards protecting C++ engine code that reaches for the Actor-singleton (`Actor()`,
  `Level().CurrentEntity()`, function-statics assumed per-actor) — needed *because* avatars are now real `CActor`
  instances that would otherwise be mistaken for, or poison, "the" singleton actor.
- **(b)** Lua `db.actor` single-actor access — solid because the avatar's `script_binding` is a deliberate no-op
  (`bind_avatar`) that never runs `bind_stalker.actor_init`, so `db.actor` structurally can never become a peer
  avatar.

This audit tests both against every surviving call site, using the three-class model from
`docs/plans/multithreading/104_actor_anchor_inventory.md`:

- **A. Camera-anchored** (`Device.vCameraPosition`, frustum, listener) — never fixed by an entity-type switch.
- **B. Actor-singleton** (`Actor()`, `db.actor`, `AC_ID`, `Level().CurrentEntity()`) — resolves to the ONE host
  actor regardless of CActor count; needs per-site peer-aware substitution.
- **C. Actor-type check on a specific object** (`smart_cast<CActor*>(enemy/target)`, Lua clsid check) —
  auto-fixed by the avatar pivot in the sense that the object now IS a `CActor`; correct going-forward pattern is
  an `xrr_is_player_dummy(id)` OR-clause, or an identity check (`pA == Actor()`) for "specifically the LOCAL
  player."

## Verdict on hypothesis (a) — partially confirmed

Every *existing* guard checked out as genuinely load-bearing where it was applied: `ActorCameras.cpp:684`
(function-static `cam_yaw_prev`/`cam_pitch_prev` clobber — every `CActor` instance, avatar included, runs
`cam_Update` every frame), and all 10 `ParentIsLocalActor` sites (`Artefact.cpp:439`, `Missile.cpp:323`,
`Weapon.cpp:1274/2249/3267/3403`, `WeaponFire.cpp:60`, `WeaponKnife.cpp:309`, `WeaponMagazined.cpp:1209`,
`WeaponMagazinedWGrenade.cpp:298`), each protecting a real singleton (`g_player_hud`'s attach slot, `Actor()`'s
own members, `Device.m_SecondViewport`, the outbound WPN_STATE_EDGE sender).

But the same reasoning predicts two things nobody had fixed yet — the sweep this hypothesis describes was
**incomplete, not wrong**:

1. A cluster of monster-ability sites where a `smart_cast<CActor*>(enemy)` *gate* is auto-fixed by the pivot
   (now correctly non-null for a peer avatar), but the function *body* still hardcodes `Actor()` for the
   side-effect (camera shake, accel-lock, particles) instead of the matched object — `controller.cpp:422-436`,
   `pseudo_gigant.cpp:389-414`, `base_monster_feel.cpp:114`, `burer.cpp:451`. Pre-pivot this was silently correct
   because the gate could only pass for the real `Actor()`; post-pivot the invariant breaks.
2. `ParentIsLocalActor` itself never reached three sibling files hitting the identical `g_player_hud`/
   `pda_shader_data` singletons: `PDA.cpp:109/524/924/932`, `CustomDevice.cpp:135/265/446`, `Flashlight.cpp:254`,
   `flare.cpp:50`.

The flip side confirms the model too: several OR-clauses that used to be load-bearing are now fully
**redundant** (`Explosive.cpp:781`, `xrr_alife_send.cpp:209`'s dummy half, `enemy_manager.cpp:305/311`,
`bloodsucker_vampire_inline.h:112`) — proof the class-identity reasoning is sound; its consequences (both "now
safe to drop" and "now needs adding") just weren't worked through project-wide.

## Verdict on hypothesis (b) — confirmed

Traced end-to-end, not just by absence of counterexamples: `CGameObject::net_Spawn` → `CScriptBinder::reload
(cNameSect())` → the spawned object's own ltx section's `script_binding` key. The real actor's `[actor]` section
binds `bind_stalker.actor_init` → `actor_binder:net_spawn` → `db.add_actor(obj)` (`db.script:102`, the *only*
place `db.actor` is ever assigned to a live object). The avatar's `[xrr_avatar]:actor` section overrides
`script_binding = xrr_core.bind_avatar`, a deliberate no-op (`xrr_core.script:312-319`), and it's a genuinely
distinct registered class — `CXrrPeerAvatar`/`CLSID_XRR_PEER_AVATAR` (`object_factory_register.cpp:260`) vs
`CActor`/`CLSID_OBJECT_ACTOR` (`object_factory_register.cpp:241`). LTX child-section keys win over inherited
parent keys (standard, load-bearing behavior used throughout this codebase's other `mod_system_*.ltx`
overrides), so an `xrr_avatar`-clsid object can never route through `actor_init`/`db.add_actor`. Grepping every
`db.actor =` assignment across all `xrr_*.script` found exactly one other hit, `xrr_patch_quests.script:372`
(inside `capture_offer_message`) — an unrelated, re-entrancy-guarded metatable stub swapped in synchronously for
a UI string capture, not a game object, and doesn't threaten the guarantee.

**Scope caveat (not a refutation):** (b) guarantees `db.actor` can never *become* a peer avatar. It says nothing
about whether every `== db.actor` / `== Actor()` site correctly *unions in* peer avatars — that's a separate,
inconsistently-applied concern. One genuine gap found: `xrr_patch_anomalies.script:459`'s `host_dyn_update_wrapper`
still measures its 15m "defer enable" safety window only against `db.actor:position()`, never a peer's — the
Lua-side counterpart of the C++ "hardcoded to `Actor()`" cluster above. A working any-player helper
(`nearest_player_dist_sqr`) already exists one file over in `xrr_patch_meet.script:88` and wasn't reused.

## Confirmed solid

- **Function-static / shared-state clobber prevention:** `ActorCameras.cpp:684`.
- **`g_player_hud` singleton attach, correctly gated:** `Artefact.cpp:439`, `Missile.cpp:323`,
  `WeaponKnife.cpp:309`, `WeaponMagazined.cpp:1209`.
- **`Actor()` state singletons (safemode/sprint):** `Weapon.cpp:1274/3267`, `WeaponMagazinedWGrenade.cpp:298`,
  `WeaponFire.cpp:60`.
- **Outbound relay identity gate:** `Weapon.cpp:2249` (WPN_STATE_EDGE send authority).
- **Engine render singleton:** `Weapon.cpp:3403` (`Device.m_SecondViewport`).
- **Neutralized-safe bare `ParentIsActor()`** (a co-located identity check already excludes avatars):
  `HudItem.cpp:527`, `PDA.cpp:287/1019`.
- **Class-C sites correctly auto-fixed, desired for avatars too:** `PDA.cpp:924/932`, `ShootingObject.cpp:524`,
  `Weapon.cpp:3025`, `WeaponMagazined.cpp:888/977/1110/1134/1155` (sound-variant selection).
- **`GameObject.cpp:1101`, `Weapon.cpp:1844`:** disjoint-class OR guards (`xrr_is_mirror_npc` +
  `xrr_is_player_dummy`) where both halves remain independently necessary — mirror NPCs and player dummies are
  non-overlapping hierarchies.
- **`xrr_relation_sync.cpp:146`, `xrr_tag_sync.cpp:138`, `xrr_mirror_registry.cpp:397`** (the predicate's own
  definition, verified verbatim): pure ID-registry semantics, correctly irreplaceable by any type check.
- **Peer-routing broadcast loops (pure ID, class-agnostic):** `pseudo_gigant.cpp:378`, `psy_dog.cpp:330`,
  `monster_enemy_manager.cpp:246-251/319`, `enemy_manager.cpp:79`, `burer.cpp:365/467-471`.
- **Textbook B+dummy pairing** (`Actor()`-identity branch kept independent from an ID-based dummy branch):
  `poltergeist_telekinesis.cpp:192-193`, `monster_enemy_manager.cpp:246-251`, `burer.cpp:467-471`
  (`StopGraviPrepare` — contrast with the broken sibling at `:451` below).
- **Lua `IsPlayerDummy` — all class-agnostic ID lookups:** `xrr_patch_common.script:16/117/126/163/190/220`,
  `xrr_net_client.script:891`, `xrr_patch_meet.script:462/472`.
- **C++ dispatch backbone, zero `CProxyStalker` residue:** `resolve_dummy_object`/`resolve_dummy_at_index`
  (`xrr_rpc_player_sync.cpp`, all 6 call sites), `xrr_net_script.cpp:143/227/257/312`, `xrr_net_rpc.h:94`.
- **`db.actor` exclusivity core + its already-built peer-parity layers:** `xrr_core.script:312` (`bind_avatar`),
  `xrr_patch_meet.script:88/100` (`alive_proxies`/`nearest_player_dist_sqr`), `xrr_patch_quests.script:1017`,
  `xrr_patch_disguise.script:379`, `xrr_patch_wounded.script:17`, `xrr_net_script.cpp:257`
  (`lua_players_nearest_in_range_xz` — explicit `Actor()` ∪ `player_dummy_host_ids()` union, the textbook fix
  shape).
- **Correctly local-only (peer coverage here would itself be a bug):** `InventoryOwner.cpp:457/473/495`.

## Dead / vestigial (safe cleanup candidates)

- **`ai_stalker.cpp:1025/1087/1137`** — re-verified complete, not incomplete. Whole-file grep confirms only
  comment residue; every live conditional now reads `xrr_is_mirror_npc(ID())` only. The round-3 cleanup holds.
- **`Explosive.cpp:781`** — the `xrr_is_player_dummy` half of `target_is_player = smart_cast<CActor*>(l_pGO) ||
  xrr_is_player_dummy(...)` is now redundant: any dummy ID already implies a successful `CActor` cast.
- **`xrr_alife_send.cpp:209`** — the `xrr_is_player_dummy` half is subsumed by the function's downstream
  `smart_cast<CAI_Stalker*>` filter (an avatar isn't `CAI_Stalker`-derived). The paired `xrr_is_mirror_npc` half
  on the same line is **not** dead — leave it.
- **`enemy_manager.cpp:305/311`** — both disjuncts of the `smart_cast<CActor const*> || xrr_is_player_dummy`
  pairs now drive the identical outcome; harmless redundancy.
- **`bloodsucker_vampire_inline.h:112`** — same redundant-OR pattern; harmless *here* (contrast with the
  execute-state sibling below, where the identical pattern is NOT harmless).
- **`controller_psy_hit.cpp:273`** — `detail::check_actor_visibility` is unreachable (only referenced from a
  commented-out block in the same file); dead before the pivot, unrelated to it.
- **`WeaponMagazined.cpp:364/450`** — gated by `EXTENDED_WEAPON_CALLBACKS`, never `#define`d in this build; dead
  regardless of the pivot.
- **`ShootingObject.cpp:452/463`** — `IsServerControlHits()`/`Level().CurrentControlEntity()` gate: post-pivot
  this now also catches the peer avatar's replayed ACTOR_SHOTS on host, but this is **not** a regression — it's
  the explicitly-documented mechanism (comments in `xrr_mirror_apply.cpp`, `xrr_rpc_player_sync.cpp`) that keeps
  ACTOR_SHOTS replay damage-free on host, exactly like the mirror-NPC gate does for stalkers.

## Gaps, ranked by likely impact

### 1. `bloodsucker_vampire_execute_inline.h:193` — confirmed regression, highest severity

`bool is_actor = !!smart_cast<CActor const*>(enemy);` now succeeds for both `Actor()` and any peer avatar. The
`if (is_actor) { ...redirect via xrr_find_nearest_proxy... }` block (lines ~195-206) was written pre-pivot to
mean "enemy really is the true host actor, look for a nearer proxy to bite instead" — it now also fires when
`enemy` is *already* a peer avatar. `xrr_find_nearest_proxy` (`xrr_mirror_registry.cpp`) uses a strict `<`
comparison with no self-exclusion, so re-finding the same object at distance 0 is a floating-point coin-flip,
not reliable self-healing. When the redirect fails to find a (different) proxy, `is_actor` stays wrongly true
and `object->xrr_vampire_proxy` is stored `false` for a bite that's actually landing on a peer. Traced into
`initialize()`/`cleanup()` in the same file: the `false` branch calls `CControlledActor::install()`,
`HUD().SetRenderable(false)`, and `Actor()->set_inventory_disabled(true)` on the **host's own** controls/HUD/
inventory — for a vampire grab that's actually happening to a different player. The peer never receives the
`xrr_on_vampire_start/_end` notifications the true-proxy path would have sent. In multi-peer sessions, the
redirect can also land on the *wrong* peer (`xrr_find_nearest_proxy` has no visibility/relevance filter).

**Fix hint:** gate the redirect block on `enemy == Actor()` identity, not bare `smart_cast`.

### 2. `burer.cpp:451` (`StartGraviPrepare`) — confirmed regression

```cpp
CActor* pA = const_cast<CActor*>(smart_cast<const CActor*>(enemy));
if (pA) { pA->CParticlesPlayer::StartParticles(...); }
else if (xrr_is_player_dummy(enemy->ID())) { xrr_send_monster_ability_effect(..., ME_GRAVI_PREPARE, ...); }
```
Pre-pivot, `pA` was only non-null when `enemy` really was `Actor()`; a peer-avatar `enemy` always took the
`else if` and got the network relay. Post-pivot, a peer avatar also satisfies `smart_cast<const CActor*>`, so
the first branch wins and the `else if` — the only thing that actually notifies the peer's own client — is now
permanently unreachable whenever the target is a dummy. `CParticlesPlayer::StartParticles` is confirmed 100%
local/non-networked (no `u_EventSend`/`GE_*` anywhere in `ParticlesPlayer.cpp`), so calling it on a peer avatar
only spawns a particle on the **host's own** render of that mirrored object — it never reaches the peer's
screen. Net effect: peers silently lose the gravi-grab warning telegraph. The sibling `StopGraviPrepare:467-471`
in the same file shows the correct pattern — independent (not `if/else if`) branches, `Actor()` used directly
rather than `smart_cast` on `enemy` — proving line 451 is the anomaly, not a design choice.

**Fix hint:** gate the particle branch on `pA == Actor()` identity.

### 3. Camera-FX/accel-lock hardcoded to `Actor()` instead of the resolved target

- `controller.cpp:422-436` (`control_hit`: psy-shock camera/PP effector)
- `pseudo_gigant.cpp:389-414` (`on_threaten_execute`: kick cam-shake + `lock_accel_for` — contrast with the
  correctly peer-routed `m_nearest` stomp loop at line 378 in the *same function*)
- `base_monster_feel.cpp:114` (`HitEntity`: claw hit-marker/`lock_accel_for`/camera effector)

All three: the entity-resolution gate is auto-fixed by the pivot (a peer avatar now passes `smart_cast<CActor*>`
or `EnemyMan.get_enemy()`), but the FX/lock body still calls `Actor()->Cameras()...`/`Actor()->lock_accel_for(...)`
unconditionally. Effect: the host's screen shakes/locks for a hit that landed on a peer, and the peer gets no
feedback via this path. **Fix hint:** gate on `pA == Actor()` and route the peer case through
`xrr_send_monster_ability_effect`, the pattern `burer.cpp:365`/`pseudo_gigant.cpp:378` already use.

### 4. HUD-item eviction cluster — highest routine-trigger frequency

`CustomDevice.cpp:135` (no guard at all, `g_player_hud->attach_item`), `CustomDevice.cpp:265` (no guard, detach),
`CustomDevice.cpp:446` (bare `ParentIsActor()` on the `pda_shader_data` global), `Flashlight.cpp:254` (no guard),
`flare.cpp:50` (no guard), `PDA.cpp:109` (`OnStateSwitch` — gates `g_player_hud->attach_item`, the global
`pda_display_factor`, and the global `CUIPdaWnd` menu), `PDA.cpp:524` (`OnMoveToRuck` — force-closes the global
PDA menu). None were converted to `ParentIsLocalActor` the way `Artefact.cpp`/`Missile.cpp`/`WeaponKnife.cpp`/
`WeaponMagazined.cpp` were for the identical `g_player_hud` call. `CXrrPeerAvatar::apply_player_state` calls
`inventory().Activate(active_slot)` on the avatar's real inventory on every slot change, driving the vanilla
`Activate → OnActiveItem/OnHiddenItem → SwitchState → OnStateSwitch` chain for real — so any nearby peer
switching to their detector/PDA/torch can evict the **observer's own** held item today. Currently likely
dormant for PDA/detector specifically (avatar detector/PDA visuals use a mesh-attach shortcut, and torch
puppeting is an explicit pending Stage-3 TODO), but the construction itself is inconsistent with the established
safe pattern and is a live landmine the moment those stages land.

**Fix hint:** apply the same `ParentIsLocalActor()` conversion already used at `Artefact.cpp:439`.

### 5. False "no ammo" callback misfire

`WeaponMagazined.cpp:303` (`TryReload` — live-reachable via `FireEnd`'s auto-reload path whenever an avatar's
own mirrored weapon runs dry), `WeaponAutomaticShotgun.cpp:213` / `WeaponShotgun.cpp:180`
(`switch2_AddCartgidge` — explicitly named in an `xrr_peer_avatar.cpp` comment as a known landmine, currently
*avoided* by routing avatar shotgun reload around the call site rather than fixed at the source). All three:
bare `ParentIsActor()` firing `Actor()->callback(eWeaponNoAmmoAvailable)` on the real local actor when a peer's
mirrored weapon legitimately runs dry.

**Fix hint:** same `ParentIsLocalActor()` conversion.

### 6. Combat-mechanic asymmetry (ability doesn't apply to peer targets)

- `controller.cpp:755` — stamina `PowerHit` + forced weapon-drop gated on `pEntity == Actor()`; a peer melee'd
  by a controller is never disarmed or stamina-drained.
- `poltergeist.cpp:575` — `Hit()`'s detection-max-out gated on `pHDS->who == Actor()`, with **no**
  `xrr_is_player_dummy` counterpart, despite the sibling file `poltergeist_telekinesis.cpp:192-193` already
  having the exact fix pattern next door.
- `burer_state_attack_shield_inline.h:91` — shield never drops early against a reloading peer;
  `actor_is_reloading_weapon()` itself is hardcoded to `Actor()->inventory()`.
- `dog.cpp:413` — jump-height tolerance bonus doesn't apply against a jumping peer target. Low severity,
  same asymmetry family as the already-accepted, documented C1 (`group_state_attack_inline.h:113`).

**Fix hint:** add an `xrr_is_player_dummy(...)` OR-clause and route the per-entity check through the resolved
object instead of the global `Actor()` helper.

### 7. `xrr_patch_anomalies.script:459`

`host_dyn_update_wrapper`'s 15m "defer enable" safety guard checks only `db.actor:position()`, never any peer
avatar's, despite the same file already modeling multiplayer participants elsewhere (lines 566-580, 779-782). A
peer standing near a reshuffling dynamic anomaly gets it enabled directly on top of them with none of the
host's own deferred-safety treatment. A working helper (`xrr_patch_meet.script:88`) already exists to reuse.

## Uncertain / needs in-game verification

- **`enemy_manager.cpp:128`** — post-pivot, `actor || xrr_is_player_dummy(...)` collapses to `actor` alone
  (dummy-true now implies actor-true), which swaps which branch scores the mutual-visibility bonus for a peer
  target: pre-pivot via the monster's own `visible_now(dummy)`, post-pivot via the avatar's own
  `memory().visual().visible_now(monster)`. Whether this is behaviorally equivalent depends on whether
  `CActorMP`/`CXrrPeerAvatar`'s visual memory is actively populated by real per-tick raycasts for a
  network-driven avatar — not confirmed by static reading.
- **`WeaponMagazined.cpp:1236`** — same unfixed `Actor()` bug class as gap #5, but the avatar's receive path
  (`apply_weapon_state`/`apply_weapon_edge`) deliberately drives reload via raw `SetState()`/`OnStateSwitch()`
  and may never actually invoke `Action()`/`Reload()` on an avatar's weapon — latent risk only, not confirmed
  live.
- **`pseudo_gigant.cpp:408-411`** — `pA->cam_Active()->Move(...)` is the one call in that block that *does* use
  the resolved `pA`, but this may be an inert no-op since a peer avatar's non-rendered host-side camera object
  has no bearing on the peer's real screen. Worth confirming whether this line does anything observable before
  folding it into a gap-#3 fix.
- **`Flashlight.cpp:254` / `flare.cpp:50`** — fully unconditional `g_player_hud->attach_item`, no guard
  whatsoever. No confirmed live-reachability today (no documented avatar-flare/torch equip path), but the same
  landmine shape as `CustomDevice.cpp`.

## Doc-104 cross-reference

This audit deliberately did not re-report anything already in `docs/plans/multithreading/104_actor_anchor_inventory.md`'s
tables verbatim (e.g. C1 `group_state_attack_inline.h:113`, `monster_aura.cpp:56`, `base_monster_feel.cpp:282`/
`pseudo_gigant.cpp:226` "Peer-screen FX parity"). Everything above is either a distinct file/line from that
inventory or was explicitly cross-checked against it.
